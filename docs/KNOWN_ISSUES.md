---
title: Known issues
parent: Reference
nav_order: 7
lede: >-
  Honest caveats, workarounds, and the platform-verification status.
permalink: /reference/known-issues/
---
## FIXED (main): a client could end a server copied from the documentation

Two programs in the documentation were wrong in a way that a remote peer
decides.  Anyone who started a server from them should compare.

The echo server of `docs/getting-started.md` did not ignore `SIGPIPE`, so
clients that sent 8 KB and closed without reading ended it (4 of 5 runs of
8,000 clients on an io_uring build, 4 of 20 on epoll).  At the
descriptor limit `xtc_net_accept` returns `XTC_E_RESOURCE`, and the
listener took that for the end: the program exited with status 0.  A
short write closed the connection, so a client that read slowly lost its
data.  It now ignores the signal, waits 10 ms and goes on at the limit,
and writes the rest when the socket has room.

`docs/tls.md` showed a handshake loop that called `abort()` on any result
but `XTC_OK` and `XTC_E_AGAIN`, which a peer that does not speak TLS
produces.  The page now shows the tested `14_tls_echo.c`, which closes
that one connection.  lts/2.9 and lts/2.1 have both texts.

Fixed by commits e947a708 and ee927eb4.

## FIXED (main): two lock files and two headers did not carry PostgreSQL's notice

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
`configure`.  lts/2.9 and lts/2.1 lack the notices too.

## FIXED (main): on 32-bit Linux, file I/O past 2 GiB went to the wrong offset

`configure` did not ask for large files, so on a 32-bit glibc host whose
compiler does not ask by itself `off_t` was 32 bits in the library.
Every offset is an `int64_t` in the API and was cast to `off_t` for the
system call, which kept its low 32 bits.  A read or write at 4 GiB or
more went to that offset modulo 4 GiB and returned `XTC_OK` with the
full count, so a write there damaged other data of the same file.  One
between 2 and 4 GiB became negative and was refused.  It concerned
`xtc_aio_*`, `xtc_fs_pread`, `xtc_fs_pwrite`, `xtc_fs_ftruncate`,
`xtc_net_sendfile`, and `xtc_tls_sendfile`.  `xtc_aio_dir_read` also
failed with `EOVERFLOW` on a file system whose inode numbers need more
than 32 bits.  The single-file amalgamation did the same.  A 64-bit
host, musl, and a meson build (meson asks for large files itself) were
not affected.  lts/2.9 and lts/2.1 have it too.

Measured on a 32-bit ARM build run under qemu: with "AAAA" at offset
4096, a write of "BBBB" at 4 GiB + 4096 returned `XTC_OK`, offset 4096
then read "BBBB", and the file was 4100 bytes long.

`configure` now runs `AC_SYS_LARGEFILE`, the amalgamation's `xtc.c`
defines `_FILE_OFFSET_BITS`, and the library does not compile where
`off_t` is not 8 bytes.  No installed header uses `off_t`, so the ABI
did not change, and a program built with either size links with the
library.  `xtc_tls_sendfile` passes an `off_t` to OpenSSL, so a 32-bit
OpenSSL must have been built with large files too, as Debian's is.  `test_aio` `/far_offset` and `/far_offset_offload` write and
read on both sides of 4 GiB; on the 32-bit build they fail without the
change, as do `/ns`, `/ns_offload`, and `/ns_kill_masked`, and all 27
cases pass with it.  On a 64-bit host they passed before.

## FIXED (main): a process that outlived many links kept an entry for each

A link is an entry on each of the two processes.  When one of them
exited, the other's entry stayed until that one exited too, so a
long-lived process that links many short-lived ones, or is linked by
them, grew by an entry a link for as long as it ran.  Every release has
it; `xtc_proc_spawn_monitor`'s entry on the watcher had the same flaw and
was fixed earlier.  Found in a review of this release.

Measured: of 200,000 links, each ended by the other process's exit, the
second half left 98 blocks with the allocator, and now leaves none.

The two entries are now one block, and each process's next link clears
out the ones whose other end is gone, once their number has doubled.
Clearing an entry at the exit itself was tried first: it searches the
list, and for a process with 30,000 links it took an exit from 5 to 62
microseconds.  `test_proc_link_race` `/link_ended` counts the blocks.

## OPEN: a monitor can leave an entry behind on a long-lived process

**Status:** open on main, lts/2.9, and lts/2.1; documented, not fixed.

Two cases, both old, of one or two entries (72 bytes each) a monitor:

- A process that monitors another and exits first, without
  `xtc_demonitor`, leaves its entry on the target until the target exits.
  200,000 short-lived watchers of one process, one after another: the
  second half left 391 blocks with the allocator.  `xtc_svr_call` and
  `xtc_fsm_call` turn their monitor off, so a completed call leaves
  nothing, but a caller that is killed while it waits does.
- `xtc_monitor` and `xtc_proc_spawn_monitor`, called in the
  `xtc_send_owned_dtor` destructor of a message left to a process that is
  gone, return `XTC_OK` for a monitor of that process: nobody takes its
  DOWN, and its entry is never freed.  (`xtc_link` and
  `xtc_proc_spawn_link` are `XTC_E_STATE` there.)

What to do today: have a short-lived watcher call `xtc_demonitor` before
it exits, from an `xtc_proc_at_exit` callback if it can be killed (then
nothing was left), and do not monitor in such a destructor.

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

## FIXED (main): under kTLS, a fault in the application's SNI callback would have ended the program

The OpenSSL backend brackets each call that can write to the socket of a
connection with `xtc_tls_enable_ktls`, to keep a `SIGPIPE` from it away
from the application, and counts that as holding a lock.  The callback of
`xtc_tls_ctx_set_sni_cb` ran inside the bracket.  Since a fault under a
lock is no longer contained (below), a fault in it would have ended the
program, and the client chooses the name that the callback reads.  No
release has that.

The callback now runs outside the bracket, as it always has without kTLS:
a fault in it ends the one process, and it sees the thread's own signal
mask.  `test_tls_ktls` `/sni_callback` checks all three.

## ADDED (main): `--enable-initial-exec` builds a libxtc.so with cheaper thread-local access

Requested from PostgreSQL running on libxtc, where a profile showed
`__tls_get_addr`: libxtc.so calls it, through `dlopen`-safe code, each
time it reads one of its thread-local variables.  With
`--enable-initial-exec` (meson: `-Dinitial_exec=true`) the library is
compiled with `-ftls-model=initial-exec` and makes no such call.  Through
libxtc.so on a 32-CPU x86-64 Linux host a fiber switch went from 102 to
69 ns, and a message and its reply from 678 to 482 ns; those are the
numbers of a program linked with libxtc.a, which gains nothing from the
option.

It is off by default, because such a library cannot be counted on to open
with `dlopen()`: glibc 2.41 refuses it ("cannot allocate memory in static
TLS block") unless the program runs with the tunable
`glibc.rtld.optional_static_tls` at 2048 or more, and on musl 1.2.5 the
attempt crashes the process.  Use it where programs link libxtc.so, and
not in a distribution's package.  The library's thread-local block is
2,208 bytes (67,744 through 2026.12.31; see the entry on 64 KiB for every
thread).  docs/PUBLISHING.md has the table.

`test/dist/test_tls_model.sh` checks a default build by opening it with
`dlopen()`, and an initial-exec one by linking it.

## FIXED (main): a crash on a loop thread could end the process with no crash dump

`xtc_crash_handler_install` promises a dump for a fatal signal.  On a
loop's thread two things could keep the handler from running, and the
process then ended with nothing on standard error.

A fiber that overflows its stack leaves no stack for a handler, so the
thread needs an alternate signal stack.  Only `xtc_fault_guard_install`
made one, and only for the thread that called it, so an overflow on an
executor's loop was never dumped unless a process there had made that
call.  The crash handler alone gave no thread one.

And an executor's thread starts with every signal blocked, and opened the
fault signals when it first ran a fiber.  A fault in a plain task or a
timer callback before that was not dumped either, and with
`--with-coro=ucontext`, the default on FreeBSD and illumos, never, because
there only the fibers' own masks are open.

Found in a review of the whole library (the first) and while fixing it
(the second).  lts/2.9 and lts/2.1 have both.

Every thread that runs a loop now opens the fault signals and gets an
alternate stack before it runs anything, and so do the library's other
threads that run the application's code and the thread that installs the
crash handler.  It is 64 KiB of address space for each, which only a
crash touches.  `xtc_proc(3)` said that the fault guard had to be
installed on each loop's thread for a fault there to be contained.  It did
not: one call has always been enough for that, and the page now says so.
`test_dump` `/dump/loop_thread_crash` overflows a fiber's stack on an
executor and on a loop run by the program's own thread, and faults in a
task and in a timer callback; the first fails on the old code.

On Windows a stack overflow on a loop thread is still not dumped
(`xtc_dump(3)`, Windows).

## FIXED (main): linking libxtc added 64 KiB to every thread of the program

The alternate signal stack the fault guard installs was a 64 KiB
thread-local array.  Thread-local storage is part of every thread of a
process, whether the thread runs anything of libxtc's or not, and glibc
takes it out of the thread's own stack and clears it.  So a program that
linked libxtc paid 64 KiB of memory for each of its threads, and with
libxtc.a `pthread_create` refused any stack of 64 KiB or less with
`EINVAL`.  Found in a review of the whole library; lts/2.9 and lts/2.1
have it too.

Measured on Linux with glibc: 74.2 KiB resident for each idle thread
before and 10.4 KiB after, which is what a program without libxtc uses
(10.0 to 10.6), and a 16 KiB stack works again.  The library's
thread-local storage went from 67,744 bytes to 2,208.

`xtc_fault_guard_install` now maps the stack, over a page nobody may
touch, and it is unmapped when the thread exits.  The call can therefore
fail with `XTC_E_NOMEM`, which it could not before.  `test_proc`
`/m8/proc/small_thread_stack` starts a thread with a 48 KiB stack, and
`/m8/proc/fault_guard_altstack` checks that the stack goes with its
thread.

## FIXED (main): a large local array on a fiber could write into another fiber's stack

Below each fiber's stack libxtc kept one page that no one may touch, so
that an overflow faults.  A compiler does not by default touch every page
of a large frame, so a function whose array is larger than what is left
of the stack and that page used memory beyond it, which usually was the
next fiber's stack, and nothing faulted.  Found in a review of the whole
library; every release has it, lts/2.9 and lts/2.1 included.

Measured on Linux with the default 64 KiB stack: a 71,000-byte array of
which only the low end was used overwrote 64 bytes of another fiber's
array in 10 of 10 runs, here, on 2.9.1, and on 2.1.15, and the process
ended normally.  With the change it faults, as does every size tried from
66,000 to 131,000 bytes.

The guard is now 64 KiB and a page (still a page on an Intel Mac, where
the compiler touches every page already and a wider guard would only make
the libpthread bug below hit more frames).  The fault handler takes a
fault anywhere in the guard for the overflow it is, and does not contain
it.  The guard is address space, not memory: a default fiber takes
132 KiB of it instead of 68, in the same two mappings, so the number of
fibers a 64-bit process can hold does not change (524,272 before and
after at a `vm.max_map_count` of 1,048,576), and a 32-bit one holds about
31,000 in 4 GiB instead of 59,500.  Spawning within the 64 stacks a
thread keeps costs the same; past them it is 1 to 4% slower, and a switch
among 4,000 fibers took 174 ns instead of 162, because the page tables
are sparser.  With up to 1,000 fibers it did not change.

Not closed: a frame that is too large by more than the guard still steps
over it (140,000 bytes did).  Only the compiler can prevent that:
`-fstack-clash-protection` makes every size fault, and the guide (Sharp
edges) and `xtc_async(3)` now say to build fiber code with it.  No
function of libxtc's own has a frame over 4 KiB.  Windows is not affected,
because its compilers touch every page.

`test_stack_guard` `/m4/stack_guard/big_array_faults` and `test_dump`
`/dump/uncontained_after_contained` overflow in one step; both fail on
the old code, on either POSIX substrate.

Fixed by commit 58f7f2bb.

## FIXED (main): a fault raised under one of libxtc's own locks was contained, and the lock stayed held

The fault guard (`xtc_fault_guard_install`) unwinds a process that
faults, unless it is in a critical section.  It did not ask whether the
fault came while the thread held one of the library's own locks.  Such a
fault was contained, the supervisor got its DOWN, and the lock stayed
held, so the next process that needed it blocked its loop for good.  An
application meets it in a callback that runs under a lock (the visitor of
`xtc_reg_members` or `xtc_reg_visit`, a process-dictionary destructor, a
`xtc_cfg` validator, an allocator hook) and in a fault inside the
allocator.  Found in a review of the whole library; lts/2.9 and lts/2.1
have it too.

Measured: with a fault in an `xtc_reg_visit` visitor, the next registry
call never returned, and with one in an allocator hook that holds a
mutex, the next allocation never did.  Both on main and on 2.9.1, and
the second on 2.1.15, which has no `xtc_reg_visit`.

Such a fault now goes the way of one in a critical section: to the crash
handler or whatever action the guard displaced, and then it ends the
process.  This is a change of behaviour.  A fault that used to be
"contained" there ends the process, and a supervisor of processes, not of
fibers, has to restart it.  `xtc_proc(3)` lists the callbacks.

The guard reads the count of held locks that the preemption timer has
always used, and eight places did not count: `xtc_aligned_alloc` and
`xtc_aligned_free`, the log drain (whose sink is the application's), the
`xtc_tnt` courier and timer lists, the shared-memory slab's free list,
`xtc_app_drain_on_signal`'s lock, the illumos AIO submission lock, and
the environment lock on Windows.  They count now, which also keeps the
preemption timer from stopping a fiber that holds one of them.

The crash handler had to follow: its listing of the loops and processes
takes those same locks.  After such a fault it now does the listing the
Windows handler does, which allocates nothing and waits on no lock, so
the process ends and leaves a core.

`test_proc` `/m8/proc/fault_escalate` faults in a registry visitor, in
`xtc_malloc`, and in `xtc_aligned_alloc`; `test_dump`
`/dump/library_lock_held` checks the dump (on the old code it never
ends); `test_unsafe_depth` checks the count in all six allocator hooks;
and `test_sim_down_kind` checks under the simulator that the process ends
(planted as 299).

## FIXED (main): a second `xtc_lrlock` writer on a loop could block the loop for good

`xtc_lrlock_publish` waits for the readers that are still in, and in a
fiber it waits by giving the loop back.  The writer held a
`pthread_mutex_t` meanwhile.  A second writer on the same loop then
blocked the loop's thread on that mutex, the first one never ran again to
see that the readers had left, and the loop was gone for good.  Two more
things followed from the same mutex: a process killed while it waited left
the lock held, and a migratable one that moved to another loop unlocked
the mutex on a thread that had not locked it, which POSIX leaves
undefined.

Found in the review of the entry above, where it mattered more: the count
of held locks belongs to the thread, and a waiting writer left it raised,
so the fault of any other process on its loop would have ended the
program.  No release has that.  The hang is on lts/2.9 and lts/2.1 too:
with a reader that leaves after 100 ms and two writers on one loop, the
loop never ran again on 2.9.1, 2.1.15, or main.

The writer's lock is now an `xtc_amutex`: a fiber parks for it, and a
plain thread blocks.  From `xtc_lrlock_write_begin` to
`xtc_lrlock_write_end` the writer's process is in a critical section, so a
fault there ends the program, as the entry above says, and a kill waits
until the lock is released.  Both are the process's own and say nothing
about its neighbours.  A write with no reader and no other writer went
from 61 to 94 ns on a 32-CPU x86-64 host; reads are unchanged.
`xtc_proc_critical_enter` and `xtc_proc_critical_leave`, which now look
the running process up as `xtc_mask_enter` does, went from 4 to 9 ns for
the pair.

`test_lrlock` has two writers on one loop, a fault and a kill beside a
waiting writer, and a writer that migrates while it waits.
`test_sim_lrlock`'s readers now yield inside their read sections, which
none did, so its writers wait; the simulator refuses a run in which a
fiber yields holding an internal lock (planted as 300).

## FIXED (main): `xtc_monitor` and `xtc_link` could return `XTC_OK` and never report the death

`xtc_monitor` and `xtc_link` looked the target up, and then put an entry
on the target's list.  A target on another loop that exited between the
two had no list left to put it on.  The entry was dropped, the call
returned `XTC_OK`, and no DOWN or EXIT ever came, so a caller that waited
for one without a timeout waited for good.  Found in a review of the
whole library; every release since 0.7.0 has it, lts/2.9 and lts/2.1
included.

Measured on a 32-CPU Linux host, with a target that exits at a random
moment around the call: 746 of 20,000 deaths lost by `xtc_monitor`, and
635 of 20,000 by `xtc_link`.  On 2.9.1 it was 250 and 53, and on 2.1.15
120 and 167.

The registry was hit through the same call.  A name registered with
`XTC_REG_MONITOR` is dropped when the reaper gets the DOWN for its
process, so a DOWN that never came left the name of a dead process in
the registry (173 of 100,000), and a restarted server was refused its
own name with `XTC_E_EXIST`.  `xtc_svr_call` and `xtc_fsm_call` were not
hit: their send fails for a target that is gone.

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
`XTC_OK`.  In the one place where a process can still run code after its
exit was reported, an `xtc_send_owned_dtor` destructor for a message it
left in its mailbox, `xtc_link` and `xtc_proc_spawn_link` are
`XTC_E_STATE`.

Change to note: a process that is running its at-exit callbacks has still
to report, so it can link and monitor, and be linked and monitored.  A
monitor taken then used to get `XTC_DOWN_NOPROC` at once, before the last
messages those callbacks send, and while the process still held what they
release.  It now gets the DOWN after them, with the real exit code.

After the change: 0 lost of 120,000 monitors and of 100,000 links, and 0
stale names of 300,000.  `test_proc_link_race` and `test_reg` race the
exit with threads (both fail on the old code), `test_proc`
`/m8/proc/proc_at_exit` links, spawns, and is monitored during an at-exit
callback, `test_send_owned` `/dtor_link` tries to link in such a
destructor, `test_oom_sweep` fails each allocation, and
`test_sim_composition` counts every DOWN and EXIT under the simulator
(planted as 297 and 298).

## FIXED (main): destroying a slab cache could run a destructor twice, or on a damaged object

`xtc_slab_destroy` runs the cache's destructor on every object still
allocated.  It took every slot that was on no free list for one, but
a slot freed by another thread sits in that thread's magazine and is
on none.  Its destructor had run at the free and ran again, so one that
closes a descriptor closed it twice.  And to tell the slots apart,
destroy wrote a marker into the second word of every slot, live ones
too: a live object that held descriptor 7 reached its destructor
holding 0.  lts/2.9 and lts/2.1 have the same code.

In a cache with a destructor, a free slot now carries a mark, written
when the object is freed and cleared when it is allocated, and destroy
runs the destructor on the slots without one.  A cache without a
destructor does nothing new.  `test_slab`
(`/m11/slab/destroy_live_objects`) covers it.

`xtc_slab.h` and xtc_slab(3) said that the constructor and destructor
run once in an object's lifetime.  They run on every allocation and
every free, as they always did; both now say so.

## FIXED (main): a thread that exited stranded the slab slots in its magazines

A thread's exit freed its magazines and not the free slots in them, so
each thread that had used a cache took up to `magazine_size` slots with
it.  Their chunks never counted as empty and no reap could release
them.  10,000 short threads that each allocated and freed 16 objects of
1 KiB left 160,000 KiB in a cache with nothing in use.  The message
envelopes come from such a cache, and creating and destroying 2,000
executors of 4 loops grew the process to 45 MiB.  On Windows a magazine
belongs to a fiber, so there each fiber that ended did the same (read
in the code, not run).  lts/2.9 and lts/2.1 have the same code.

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

## FIXED (main): a thread that outlived a slab cache could be handed the next cache's memory from the old one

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
destroyed each manager, 2,000 passed.  lts/2.9 and lts/2.1 have the
same code.

A cache now has a number that is never used again, and a magazine is
found by that number, so one that outlives its cache matches nothing.
A thread's table holds 8 magazines; when it is full, the ones of
destroyed caches are dropped to make room.  The fast path compares a
number where it compared an address, and costs no more.  `test_slab`
(`/m11/slab/magazine_outlives_cache`) gives every cache one address,
and on the old library a long-lived thread's second cache hands it
four objects that are not the cache's.

## FIXED (main): the lock manager missed deadlocks, aborted lockers in none, and could overflow a fiber's stack

The deadlock detector had five faults.  lts/2.9 and lts/2.1 have the
same code.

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

## FIXED (main): a lock manager that could not be created leaked its slab

`xtc_lockmgr_create` makes the slab for its lock entries and then
allocates the array of partitions.  When that allocation failed it
returned `XTC_E_NOMEM` and left the slab behind, in the process's list
of caches, for as long as the process ran.  lts/2.9 and lts/2.1 have the
same code.  It now destroys the slab.  `test_oom_sweep`
(`/coverage/oom_sweep/lockmgr`) fails each allocation of a create, a
locker, and a first lock in turn, and requires that nothing is left.

## FIXED (main): an upgrade could return XTC_OK and leave the locker without the new mode

When `xtc_lock_upgrade` has to wait, its grant is a second lock of the
locker on the object, and the call then dropped the older of the two.
It took the locker's next-newest lock for that one.  Two procs may share
a locker, as two procs of one transaction do.  If the other proc took
another lock on the object after the grant and before the upgrade
returned, the next-newest was the upgrade's own.  The call returned
`XTC_OK`, the locker was left with two shared locks, and another locker
could share what the caller thought it held exclusively.  lts/2.9 and
lts/2.1 have the same code.  A program in which each locker belongs to
one proc or thread could not meet it.

An upgrade now raises the very lock it was called for, and drops the one
it waited with.  `test_lockmgr` (`/m13/lockmgr/upgrade_shared_locker`)
covers it, and two upgrades of one lock at once.  `test_sim_lockmgr`
covers it on a seeded schedule, with planted bug 309.

## FIXED (main): releasing another locker's locks could leave an exclusive lock with two holders

`xtc_lock_release_all` and `xtc_lockmgr_failchk` may be called for a
locker that is waiting in `xtc_lock_get` somewhere else.  If the lock
had just been granted to that wait, and the waiter had not run yet, the
call released the lock and freed the waiter's entry.  The waiter then
ran, read the freed entry, and returned `XTC_OK`, while the lock was
free for the next locker to take as well.  `xtc_lock_put` for another
locker did the same.  lts/2.9 and lts/2.1 have the same code.

A lock is now the locker's only once the call that waited for it
returns.  Until then, releasing the locker's locks aborts the wait,
which returns `XTC_E_DEADLK`, as it does for a wait not yet granted,
and the lock is free at once.  `xtc_lock_put` finds no lock there and
returns `XTC_E_INVAL`.  `test_lockmgr` (`/m13/lockmgr/grant_not_seen`)
and `test_sim_lockmgr` cover it, the latter with planted bug 301.

## FIXED (main): a reap of every slab cache could walk into one being destroyed

`xtc_slab_reap_all` walks the list of live caches and reaps each one.
`xtc_slab_destroy` freed the cache's chunks and its lock first and took
the cache off that list last.  A reap on another thread in between
found the cache, released its chunks a second time, and the process
died on the double free.  `xtc_slab_reaper_spawn`'s proc and the
memory-pressure listener (`xtc_slab_pressure_create`) both call
`xtc_slab_reap_all`, so a program that uses either and destroys a cache,
a loop, or a lock manager could meet it.  lts/2.9 and lts/2.1 have the
same code.

Destroy now leaves the list first, under the list's lock, which a reap
of every cache holds for its whole walk.  So a destroy can wait for a
reap in progress.  The list runs through the caches themselves now, so
a cache can no longer miss it because memory ran out.  `test_slab`
(`/m11/slab/destroy_vs_reap_all`) creates and destroys 5,000 caches
beside a thread that reaps in a loop; it aborts on the old library.

## FIXED (main): on io_uring a forked "isolated" child could crash its parent

A security fix, for the io_uring backend (the default on Linux with
liburing).  A child of `xtc_osproc_spawn` that runs a callback
(`opts.fn`, `xtc_osproc_isolated_spawn`) or of `xtc_xproc_spawn` is a
fork, and a fork copies private memory but not shared mappings.  The
submission and completion rings of every loop are shared mappings, so
the child wrote in the same rings as its parent.  A completion holds an
address that the loop follows.  Measured: a child that filled those
areas with one byte value and exited ended its parent with a `SIGSEGV`
at the loop's next wait, 3 of 3 times.  The entry on inherited
descriptors below does not cover it, because a mapping stays when its
descriptor is closed.

The child now puts blank private memory over each ring, and closes the
ring's descriptor, before the callback runs.  It does so for
`XTC_OSPROC_KEEP_ALL` too.  The child can create and run loops of its
own, and can destroy one that came with the fork, before or after that.
It cannot run an inherited one, whose rings and descriptors it no longer
has.  (Through 2026.12.31 a child that destroyed a loop on which the
parent had file I/O in flight aborted.)  A program that calls `fork(2)`
itself is not changed: its child shares the rings until it execs, so it
must not use the parent's loops.  Memory that the program itself maps
shared is still shared with a callback.

`test_osproc` `/fn_no_ring_share` counts the rings a child holds, for a
running executor with preemption and while other threads create and
destroy loops, and fails before.  `/fn_old_loop` and `/fn_old_loop_aio`
destroy inherited loops in both orders.

Fixed by commits 36c3a5a4 and 281f1ae8.

## FIXED (main): a child process could end a server or a supervisor in its parent

A security fix.  An `xtc_app` asks a child to finish with a message of
public bytes, `XTC_APP_SHUTDOWN_MSG`, and its receivers looked at the
bytes alone.  A child process whose messages `xtc_xproc_recv_from` (or
`xtc_xproc_sup_t.recv_to`) delivers to such a receiver could send the
same bytes.  Measured with each of the four: a server of
`xtc_svr_child_main` without `handle_info`, a nested supervisor
(`xtc_sup_child_main`), a registry's reaper, and the body of another
supervised child process (`xtc_xproc_child_body`, which passed the
request on, so that process ended too).  Each ended cleanly, so a
`TRANSIENT` spec did not restart it, and the nested supervisor did not
restart its own `PERMANENT` child either.

The parent's relay now marks what it delivers as a child's message, and
those four receivers do not take such a message for a drain request.
For an application nothing changes: the message arrives as before.  The
parent's own drain still reaches a child process and everything in it.
`xtc_app_is_shutdown_msg` sees bytes alone, so a receiver of the
program's own that both drains and hears from a child compares the
sender with the pid `xtc_xproc_recv_from` returned.

`test_xproc` `/child_cannot_drain` tries all four in both directions and
fails before.  `test_sim_forged_down` sends such messages across three
loops; planted bug 312 takes one and is caught at the first seed.

Fixed by commit 7dd2e9c5.

## FIXED (main): a supervised child whose restart failed was gone, and nothing said so

Under `XTC_SUP_ONE_FOR_ONE` and `XTC_SUP_SIMPLE_OFO`, when a child died
and the spawn of its replacement failed for want of memory, the
supervisor dropped the error.  It stayed alive with the child missing
for good, and `xtc_sup_n_restarts` counted the restart that had not
happened.  Measured with one permanent child and one failed allocation:
a second later the supervisor was alive, no child was running, and the
count read 1.

A failed restart now counts as another death of that child.  It takes
its place in the restart budget (`max_restarts` within `period_ns`) and
is tried again after the child's next backoff delay, or after 100 ms for
a child without one.  The child comes back once there is memory, or the
supervisor gives up, which its parent or `xtc_app_run` sees.  So under
lasting memory pressure a supervisor now ends where it used to go on
without the child.  A restart counts only when its spawn succeeds.
Group restarts (`one_for_all`, `rest_for_one`) already stopped the
supervisor on a failed spawn and still do.

`test_sup` `/respawn_fails` and `test_sim_sup_backoff` (planted bug 308)
fail before.

## FIXED (main): a forked "isolated" child held the parent's sockets and other children's channels

A security fix.  A child of `xtc_osproc_spawn` that runs a callback
(`opts.fn`, `xtc_osproc_isolated_spawn`) or of `xtc_xproc_spawn` kept
every descriptor the parent had open; only a child that execs closed
them.  `xtc_osproc(3)` recommends these calls for untrusted work and
said that a POSIX child does not inherit the parent's descriptors,
without saying that this was true of the exec form only.  Measured with
two children of one parent: the second found the parent's listening
socket, an open file, and the first child's control channel, sent the
first child a request on it, and read the answer.

The child now closes every descriptor above 2 before the callback runs,
except its control socket.  A program whose callback uses a descriptor
of the parent's names it in the new `xtc_osproc_opts_t.keep_fds`, or
keeps them all with `XTC_OSPROC_KEEP_ALL`.  This is a behaviour change:
a callback that relied on an inherited descriptor finds it closed.  A
loop that the parent made is such a use: a callback that ran one (it
worked where the parent had not run it yet) must create its own.

Two things follow from the numbers being free again in the child.  The
library forgets what it remembered by number: TLS sessions, the parent's
channel, the descriptors of inherited loops and of inherited
`xtc_osproc_t` and `xtc_xproc_t` handles, the thread's `xtc_thrd_wait`
channel, and a default logger's `sink_fd`, which becomes standard error.
And an app armed with `xtc_app_drain_on_signal` passed its handler and
its pipe to the child, so a `SIGTERM` for the child drained the parent's
app and left the child running.  `xtc_xproc_destroy` ends a child with
that signal, so in such an app destroying one live child shut the whole
app down.  The child now has the disposition from before.

What the fork still shares is memory: the child has a copy of all of it,
keys included.  Both man pages now say so and name the forms whose child
is a fresh image (`opts.argv`, `xtc_xproc_spawn_entry`).

`test_osproc` `/fn_no_fd_leak` and `/fn_fd_reuse`, and `test_app`
`/drain_child_sigterm`, fail before.

Fixed by commits c1df135d and 281f1ae8.

## FIXED (main): after a timeout, `xtc_osproc_call` returned the previous request's reply

A security fix.  `xtc_osproc_call` sends a request to a worker process
and takes the next frame from the channel as its reply.  A call that
timed out left its reply on the way, so the next call got that one, the
call after it got the second request's, and so on: a caller asking
about "bob" was told `XTC_OK` and "record of alice".  The man page did
not say that a worker must be replaced after a timeout.  The timeout
also did not bound the send: a 1 MiB request with a 100 ms timeout to a
worker that had stopped reading was still waiting after 5 seconds.

A call that fails once it has begun to send now ends the handle's use
for calls.  Every later call returns `XTC_E_STATE`, and the program
replaces the worker, as `examples/30_sandbox` always did.  That covers a
caller killed in its wait, a reply longer than `max_reply`, and a second
fiber that calls while the first is waiting, which used to share the
channel and could take the other's reply.  The timeout bounds the whole
call.  Request numbers in the frames would have let a handle live on,
but a worker may write these frames by hand, and such a worker would
stop working.

`test_isolated` `/call_after_timeout` and `/call_timeout_covers_send`
fail before.

Fixed by commit c6e37cbe.

## FIXED (main): an `xtc_tnt` send went on after the close, to the next connection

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

Fixed by commits 44636594, 724977a9, and 1e4b6215.

## FIXED (main): one message to an `xtc_tnt` shard's process stopped the shard

A shard and each of its I/O couriers is a process, and waits for a
descriptor with `xtc_proc_wait_fd`, which returns at once while the
process has mail.  Neither reads its mail.  So one `xtc_send` to a
shard's process made every later wait of it return at once without
yielding, and its loop ran nothing else again: 0 timer messages in the
next second where there had been about 950.  One to a courier ended its
recv with -1, as if the connection had failed.  The library sends
neither anything, but `xtc_inspect_procs` shows both (`tnt-shard`,
`tnt-io`), so a program that messages every process it finds could do
it.  Both now wait with `XTC_WAIT_FD_ONLY`.  `test_tnt_close`'s `MAIL`
fails before.

## FIXED (main): an `xtc_tnt` operation that could not start never completed

A shard runs a staged operation on a courier, and made a new one for it
after the handler had returned.  With no memory for the courier the
operation was dropped: the handler had been told `XTC_TNT_IO_OK`, no
completion came, and the Isolate waited for good, or a close left its
descriptor open.  The call that stages the operation now takes the
courier, and returns `XTC_TNT_IO_TOO_MANY` when there is none to be
had.  Code that handled that result for a full turn needs no change.
`test_tnt_close`'s `NOMEM` fails before.

## FIXED (main): a child process could answer an `xtc_svr_call` made in its parent

A security fix.  An `xtc_svr_call` from a process took for its reply any
message in the caller's mailbox that ended in a constant eight-byte
marker and the call's tag, and tags count up from 1.  A server told a
call, a cast, and its stop kick from other messages by the first byte.
`xtc_fsm` did the same with its own marker, and a supervisor took any
message that began with `'A'` for an `xtc_sup_add_child` request, whose
bytes hold the function to run.  That was safe while only code in the
same process could send a message.  Since 2.4 `xtc_xproc_recv_from`
delivers a child process's frames into a mailbox with the bytes the
child chose.

Who was affected: a program whose process receives from a child it does
not trust and also makes an `xtc_svr_call` or `xtc_fsm_call`, or that
names a server, a machine, or a supervisor as the receiver.  Measured,
with a server that only ever answers "no" and a child that sent forged
replies: all three calls returned the child's "yes".  Forged calls ran
`handle_call`, and the server's answer went to a process that the child
named.  A supervisor sent a forged request ran the function named in it
(measured with an `xtc_send` of the bytes, which is what a relay does
with a child's frame).

It did harm without an attacker as well.  A plain `xtc_send` of
"Cancel order 42" to a server reached no callback, a message of one
byte `'S'` neither, and "Xylophone solo in the third act" arrived in
`handle_cast` as "n the third act".  `xtc_svr(3)` promises
`handle_info` such a message as it was sent.

What a message is now travels in its envelope, where a DOWN's mark has
been since 2.1.4 and 2.2.0, and only the library's own call, cast,
reply, and request functions set it.  The library's receivers decide by
that and never read it from the payload, the registry's reaper
included.  (The drain request, `XTC_APP_SHUTDOWN_MSG`, is public and
any process of the program may send it, so it is still told by its
bytes, but not in a child process's message: see the entry above.)  A
frame that a relay forwards from another process never carries one of
these marks.  The markers and kind bytes are gone from the frames: a
program that built these frames by hand to talk to a server (never
documented) now reaches `handle_info`.  A server with no `handle_cast`
gets an `xtc_svr_cast` in `handle_info`, now as the caller's bytes
alone; through 2026.12.31 the library's 16-byte frame came with them.

One thing that used to work does not any more: passing a call or a cast
on by its bytes.  A router that took an `xtc_svr_call` with `xtc_recv`
and sent the bytes to the real server with `xtc_send` got its caller an
answer; now the server's `handle_info` gets them and the call times out.
An `xtc_svr_cast` to an `xtc_xproc_child_body` with
`xtc_xproc_sup_t.forward` set reached `handle_cast` of a server at the
child process's root; now it reaches `handle_info`.  Neither was
documented.  A router has to be a server whose `handle_call` calls the
real one, and a child process is sent plain messages.

`test_xproc` `/child_cannot_forge` is the child and its forgeries,
`test_svr` `/raw_send_verbatim` the plain sends, and `test_svr`
`/inproc_reply_not_spoofed` the same-process form; each fails before.
`test_sim_forged_down` sends forged replies, calls, and requests across
three loops; planted bugs 304 to 307 each take one of them again and
are caught at the first seed.

Fixed by commit a191af6b.

## OPEN: on wolfSSL, and on mbedTLS at TLS 1.3, resuming renews a ticket's lifetime

`session_tickets` is how long a ticket is good for.  A connection that
resumes can get a new ticket, and on these two the new one starts a new
lifetime.  With 3 seconds, a client that saved each new session was still
resuming after 9 to 10 seconds.  A resumed handshake shows no
certificate, so such a client is never checked again, although its
certificate has expired or been revoked since.  OpenSSL, GnuTLS, and
mbedTLS at TLS 1.2 stop at the first ticket's end.

Both libraries write the ticket themselves and put the current time in
it.  Carrying the first ticket's time along would take a ticket callback
of our own on each, which is not written.  Until then, a server that must
check again makes a new context with new ticket keys; `xtc_tls.h` and
xtc_tls(3) say so.  lts/2.9 has it as well.  lts/2.1 has no
`session_tickets`.

## FIXED (main): a TLS handshake started by a read or a write skipped a check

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
at 1.2).  It is `XTC_E_INVAL` there now, as it was on wolfSSL and
SChannel.  lts/2.9 and lts/2.1 have the defect.

`test_tls_client` `/first_io_checks_name` fails on the old code on
wolfSSL, `test_tls_server` `/first_io_checks_client` on mbedTLS, and
`test_tls_client` `/name_fixed_at_start` on all but wolfSSL.

Fixed by commit 204011a0.

## FIXED (main): an OpenSSL context from NULL opts missed part of the hardening

`xtc_tls_ctx_create(role, NULL, ...)` returned a context without two of
the defaults that `xtc_tls.h` says every context has: renegotiation was
not disabled, and a write that returned `XTC_E_AGAIN` could not be
retried from another address.  Such a retry failed with
`XTC_E_INTERNAL`, which a client that moves its buffer between attempts
could not tell from a broken connection.  The code for NULL opts jumped
over the lines that set them.  They now come first.  BoringSSL and
LibreSSL builds had the same code; the other backends do not have these
two settings.  lts/2.9 and lts/2.1 have the defect.

`test_tls_client` `/null_opts_moved_write` fails on the old code on
OpenSSL and BoringSSL.

Fixed by commit a85c808e.

## FIXED (main): a context chosen by SNI did not keep its own TLS version limits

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
lts/2.9 and lts/2.1 have the defect.

`test_tls_server` `/sni_version` fails on the old code on OpenSSL.

Fixed by commit d37b4f71.

## FIXED (main): an encrypted key with no `passphrase_cb` stopped a server at a prompt

`xtc_tls.h` says that an encrypted `key_file` with no `passphrase_cb`
fails to load and never prompts.  On the OpenSSL backend
`xtc_tls_ctx_create` printed "Enter PEM pass phrase:" on the terminal and
waited, so a server started from a shell did not start and reported
nothing.  The backend installed its callback, which answers "no
passphrase" when the caller has none, only when the caller had one.  It
always installs it now, and the create fails with `XTC_E_INVAL`.
LibreSSL prompted too.  BoringSSL has no prompt, and the other backends
do not prompt either.  lts/2.9 and lts/2.1 have the defect.

`test_tls_server` `/encrypted_key_no_prompt` loads such a key in a
process whose terminal is a pty.  On the old code it fails on OpenSSL
and LibreSSL.

## FIXED (main): every TLS backend but OpenSSL ignored `crl_file` and other options

`xtc_tls_ctx_create` accepted options its backend never read.  On GnuTLS,
mbedTLS, and wolfSSL a client whose `crl_file` revoked the server's
certificate connected to it, and so did one whose `crl_file` did not
exist.  `cipher_list`, `ciphersuites_13`, and `groups` were dropped the
same way, whatever they held, and `passphrase_cb` was never called, so an
encrypted key failed as a bad one.  GnuTLS, and mbedTLS at TLS 1.3, used
the client's cipher order with `prefer_server_ciphers` set.  BoringSSL
ignored `ciphersuites_13` and `groups`.  SChannel read none of them, nor
`alpn_protos`, nor a client's `cert_file` (read in the code, not run).
The header said that `crl_file` enables revocation checking.

Each backend now refuses, with `XTC_E_NOSYS`, every option it does not
implement, as it already did for the two resumption options; xtc_tls(3)
says which those are.  BoringSSL honors `groups` now.  No option was
added to a backend: revocation checking is still on the OpenSSL backend
only.

A program that sets one of these options on a backend without it now
fails at startup, where before it ran without what it had asked for.
lts/2.9 and lts/2.1 have the defect.

`test_tls_server` `/no_option_ignored` fails on the old code on
BoringSSL, GnuTLS, mbedTLS, and wolfSSL.

Fixed by commit 298b9336.

## FIXED (main): a resumed TLS session skipped the checks of the context it resumed on

A resumed handshake carries no certificate, so what was checked is
whatever the first handshake checked.  libxtc let a session from one
context resume where another would have checked more.  Resumption is off
unless `session_tickets` or `session_cache_size` is set.

On a server, a client with no certificate saved a session from a context
that asked for none and offered it to one that requires one
(`XTC_TLS_VERIFY_REQUIRE`).  It was accepted.  So was a client certified
by one tenant's CA at a tenant that trusts another CA.  Measured:

- OpenSSL, TLS 1.2 and 1.3, with both options set: between two contexts
  given the same ticket keys, and, with no keys loaded, between a
  listener and the context its SNI callback selects, because the swap
  keeps the listener's cache and keys.
- mbedTLS, TLS 1.2, between two contexts given the same ticket keys.

The same cause refused clients that should have been served.  On OpenSSL
with `session_tickets` and no `session_cache_size`, every client that
returned with a session to a server that checks client certificates
failed its handshake, with a certificate or without.  LibreSSL failed
them at TLS 1.2.  On GnuTLS a client that held the right certificate
failed when it offered a session from a context with other settings.

On a client, a session saved from one host and offered on a connection
set to another name completed against the first host, and one saved by a
context that verifies nothing was accepted by one that does.  OpenSSL
and wolfSSL did both at TLS 1.2 and 1.3, BoringSSL and mbedTLS at 1.2,
and LibreSSL the second at 1.2.  `xtc_tls.h` said a session from another
server is `XTC_E_INVAL`; no backend checked.

On OpenSSL the cipher and group lists belong to what a context trusts.
`@SECLEVEL` in `cipher_list` sets the weakest certificate it accepts, and
at TLS 1.2 a certificate on a curve that `groups` leaves out is refused.
A client whose 1024-bit certificate one server refused came in with a
session from another that had `@SECLEVEL=0` and was otherwise the same,
at TLS 1.2 and 1.3.  A P-256 certificate passed a P-384-only server the
same way at 1.2, and so did a cipher the second server does not allow.

Each context now has an identifier, a hash of its verify mode,
`cipher_list`, `ciphersuites_13`, and `groups`, the contents of
`cert_file`, `ca_file`, and `crl_file`, and the names and contents of the
files in `crl_dir`.  OpenSSL puts it in every session as the session id
context.  mbedTLS and GnuTLS, which have no such field, derive their
ticket key from it and the key the caller loads.  A client's saved
session carries it with a hash of the host name, and is offered only
where both are the same.  In every other case the client gets a full
handshake.  Two processes with the same files, settings, and ticket keys
still resume each other's sessions.

A connection that an SNI callback moves to another context is checked
under the settings of both, because `groups` stays the listener's, so its
sessions carry a hash of both identifiers.  They resume through a
listener and a context with the same settings as those two, and not at
either one alone.

A saved session also carries a hash of its own bytes now, and
`xtc_tls_session_set` returns `XTC_E_INVAL` if they do not match it.
Damaged bytes used to go to the TLS library: GnuTLS 3.8.9 crashes in the
handshake on most TLS 1.3 sessions that were cut short, as a file that
was not written to the end is.  The hash has no key, so it finds damage
and not a change made on purpose.

What changes for a caller: tickets issued before the upgrade do not
resume after it, and a session saved with `xtc_tls_session_get` before
it is `XTC_E_INVAL` from `xtc_tls_session_set`.  Saved sessions are 68
bytes longer.  Servers that share ticket keys but not every setting in
the list above, for instance because each has its own certificate, run
full handshakes for each other's clients.  A process that replaces its
certificate, CA, or CRL file, or changes a file in `crl_dir`, and
builds a new context stops resuming the old one's sessions.  That is how
a revocation reaches a client that has a saved session: the context that
made the session goes on resuming it until it expires, because a resumed
handshake checks no CRL.  If `cert_file` or `ca_file` cannot be read
twice, or changes while the context is made, or `crl_dir` holds something
that is not a readable file, the context resumes only its own sessions.
A `cert_file` or `ca_file` that is replaced and put back within one
`xtc_tls_ctx_create` is not noticed.  `crl_file` is read once, so the
identifier always stands for the CRLs the context has.

lts/2.9 has all of this.  lts/2.1 has no resumption options and is not
affected, apart from wolfSSL's shared cache (below).

`test_tls_resume` `/trust_scope`, `/returning_client`,
`/session_other_peer`, and `/sni_settings`, and `test_tls_server`
`/sni_session_scope`, cover each case on every backend that can run it.
On the old code `/trust_scope` fails on OpenSSL, GnuTLS, and mbedTLS,
`/returning_client` on OpenSSL and LibreSSL, `/session_other_peer` on all
but GnuTLS, and `/sni_settings` and `/sni_session_scope` on OpenSSL, the
only backend that runs those two.

Fixed by commits 17d978a5, 61aa39ea, 3b224bfb, 17d3d643, 683f4d89, and
c8a73588.

## FIXED (main): a wolfSSL client's TLS 1.2 handshake failed when its ticket was refused

A client that offers a saved session to a server that can no longer open
the ticket, for example after the server restarted with a new key,
should get a full handshake.  On wolfSSL, at TLS 1.2, the handshake
failed.  Measured with wolfSSL 5.7.2 against two `openssl s_server
-tls1_2` processes: the client saved a session from the first, offered
it to the second, and got `XTC_E_INTERNAL`.  OpenSSL, GnuTLS, and
mbedTLS clients connected, and so did wolfSSL's at TLS 1.3.

wolfSSL's client takes the server to have resumed whenever the session
it offered holds a ticket, and then treats the server's certificate as a
message out of order, unless its hello carried an empty session ID.
`xtc_tls_session_set` now clears the session ID it offers.  The call for
that is in wolfSSL builds made for OpenSSL's whole API, nginx, or
HAProxy, which the packaged ones are; a build without it keeps the old
behavior.  lts/2.9 has the defect; lts/2.1 has no session calls.

`test_tls_resume` `/restarted_server` offers a ticket to a second server
with a new key, and to one with tickets off, at TLS 1.2 and at the
backend's best version.

## FIXED (main): on wolfSSL a session from one server context resumed on another

wolfSSL keeps one session cache for the whole process, and a server
resumes from it by session ID without being asked.  So a TLS 1.2 client
that connected to one server context, and saved the session, resumed it
on any other server context in the process.  When the second context
required a client certificate (`XTC_TLS_VERIFY_REQUIRE`), it accepted
the client without one.  Any TLS client can do this: it was measured
with `openssl s_client -tls1_2 -no_ticket` and no shared ticket keys.

On main and lts/2.9 it needs `session_tickets` above 0, because with
both resumption options at 0 the backend already turned the cache off.
On lts/2.1, which has no resumption options and left the cache alone, it
happens with the default options.  The other backends refused the
session in the same test.

A wolfSSL server context now never uses that cache.  Resumption through
tickets is unchanged: a ticket is sealed under the key of the context
that issued it.  A TLS 1.2 client that does not take tickets no longer
resumes on wolfSSL, where `session_cache_size` is `XTC_E_NOSYS`.

With both options at 0 a wolfSSL server also still issued TLS 1.2
tickets, though the page says tickets are off.  It no longer does.

`test_tls_server` `/session_id_scope` runs that client against two
contexts.  On the old code it fails on wolfSSL.

Fixed by commit d76a11d6.

## FIXED (main): GnuTLS and wolfSSL accepted TLS versions below the minimum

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
ignores it (3.8.9).  The backend now needs GnuTLS 3.6.3, which has that
call; configure and meson refuse an older one.

A peer that speaks only TLS 1.0 or 1.1 can no longer connect, and a
GnuTLS server with a `min_version` of TLS 1.3 now accepts a client that
speaks only 1.3, which it refused.  OpenSSL, LibreSSL, BoringSSL, and
mbedTLS passed the same test before the change.  lts/2.9 and lts/2.1
have both defects.

`test_tls_server` `/version_floor` sends a server a TLS 1.0, 1.1, and
1.2 ClientHello and pairs a 1.2-only server with a 1.3-only client.  On
the old code it fails on GnuTLS at the 1.0 hello and on wolfSSL at the
1.1 one.

Fixed by commits 01c91b98, fe277d2e, and 72425a85.

## FIXED (main): beside a fiber that computes, I/O and timers waited for 64 of its runs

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

Measured on one loop, on an x86-64 Linux host, before and after:

| beside one fiber that yields every | 10 ms | 1 ms |
|---|---|---|
| 8 kB writes per second, io_uring | 1.8, 99 | 16, 977 |
| 8 kB writes per second, epoll | 50, 99 | 499, 985 |
| kill of the writer to its DOWN, io_uring, ms | 620, 10 | |
| a 1 ms sleep ends late by at most, ms | 629, 9 | 62, 0 |
| a ready socket is served after at most, ms | 626, 10 | |

A yield between two fibers that do nothing else takes 4 ns more on
io_uring and 3 on epoll (6 and 4%, about 68 ns before; median of six
code layouts), and 3% more with a yield budget set.  On a 96-CPU
bare-metal host, where a yield takes longer, the performance gate
measured 92.8 and 99.8 ns (7.5%).  A loop that never yields does not
read the clock for this, and its runs take the same time.

What gets worse.  On a saturated loop whose requests compute for long
and yield, messages between its procs wait longer than before, and so do
sleeps in some loads.  Before, such a loop polled only when its queue
was empty or after 64 runs, so a message found few tasks ahead of it and
ready connections waited instead.  Means in ms, before and after, on
io_uring, over 20 s (three runs each); on epoll, in shorter runs, the
first two rows are the same and the mixed ones similar:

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
times per second there, and now does 290 to 510 times.  In exchange a
client that echoes a byte makes 40,000 to 96,000 round trips per second
where it made 4 to 180, and a 1 ms sleep ends 63 to 83 times per second
where it ended twice.  Why the writes fall that far was not looked into.
With two or more CPUs, and on io_uring, writes go up as in the first
table.

What remains.  A run is never interrupted, so each file operation still
takes one run of the computing fiber, or one of each when there are
several (and more beside a batch, see the next entry): 10,000 writes
take 100 s beside one fiber with 10 ms runs and 400 s beside four.  When
runs turn from short to long the first poll can come 9 runs late: 90 ms
in the worst case seen with 10 ms runs (200 ms before), and 20 ms with a
yield budget.  Two cases are as they were.  Fibers that yield after runs
just under 1 ms can hold I/O and timers for 64 of them, at most 64 ms.
And two procs that only message each other and compute 10 ms for each
message, without a yield, keep the queue from being empty and hold
timers for 64 runs.  Pinned and migratable fibers still delay each
other; see the entry after that.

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
twice as many on io_uring beside 10 ms runs.  Beside batches it is not;
see the next entry.

`test_aio` `/busy_runs` counts the runs that ten writes and ten sleeps
take beside 10 ms runs, with and without a yield budget.  Before the fix
the sleeps took 605 on io_uring and 604 on epoll, against a bound of 30;
now they take 10 or 11.  `/busy_wide` counts them for what one poll has
to take in at once: a wake from a plain thread, 80 pipes, and four
direct writes.  `/busy_served_timer`, `/busy_served_msg`, and
`/busy_served_yield` count the requests that a due timer, or a message
with its reply, waits for on a busy loop, one case with another thread
that sends.  `test_sim_fd_ready` checks under the simulator that a fiber
that computes does not hold an fd or a timer, and that a busy loop
without yields does not hold a timer or a message (planted bugs 310,
311, and 313).  No other simulator test's output changed.

The LTS lines 2.9 and 2.1 have the same defect and keep it: the change
was made there too, and taken out again.  It made a bare yield 10%
slower on 2.9 (93.0 to 102.7 ns), and on 2.1 it cost requests between
two loops 8% (1.457 to 1.341 million per second).  Both are over the
limits of the performance gate for a release.  Their entry has the
workaround.

## OPEN: beside a fiber that computes, a batch of file operations holds up other I/O on io_uring

`xtc_aio_submitn` and `xtc_aio_preadn` give io_uring one completion for
each request, and all of them wake one fiber.  After a long run that
yields the loop takes no more events before it has made as many runs as
the last poll returned events (the entry above), and it counts
completions, not fibers.  So beside a fiber that computes, a batch of N
requests can hold every other ready fd and completion of the loop for up
to N of that fiber's runs, at most 64.  Timers and wakes from other
threads are not held.  One fiber with 10 ms runs, one that reads in
batches, and beside them one that reads 4 kB at a time and one that
echoes a byte; per second, before the fix of the entry above and after
it:

| requests in a batch | batches | single reads | echoes | longest echo, ms |
|---|---|---|---|---|
| 1 | 2.0, 99.7 | 2.0, 99.3 | 3.7, 99.7 | 610, 20 |
| 16 | 1.3, 14.7 | 1.3, 14.7 | 3.3, 15.0 | 610, 73 |
| 64 | 0.3, 3.7 | 0.3, 3.7 | 2.0, 12.3 | 611, 103 |

So it is better than it was in every row, and far from what single
operations get.  On epoll there is no such limit (98 or more of each per
second), because file operations complete on the blocking pool there.
To avoid it, submit smaller batches on a loop where fibers compute, or
keep the two on different loops, or let the computing fiber wait on an
fd that is always ready instead of calling `xtc_yield`: then batches,
single reads, and echoes get 50 per second each, before and after the
fix, with 1, 16, and 32 requests in a batch.  Counting the fibers woken
instead of the completions would cure it; that is for a later release.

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
kind; procs are pinned unless `xtc_proc_opts_t.migratable` is set.
lts/2.9 and lts/2.1 are the same.

## FIXED (main): an idle loop looked for work to steal when there was none

Reported from PostgreSQL running on libxtc.  A loop of an executor
whose run queue empties looks at every other loop for work to steal,
twice, before it waits.  It did so although no proc was migratable, so
that nothing could be stolen, and on 64 loops that was the largest
single function in the profile of libxtc.  It now returns at once
when no unpinned task is alive.

Measured with two procs on one loop that pass a byte back and forth
through pipes, every proc pinned: one wait went from 1,645 to 1,375 ns
on 64 loops and from 1,408 to 1,368 ns on 8.

A task that becomes stealable just then is not missed: the loop
publishes that it is about to block and counts again, and the spawn
wakes it.  With that wake taken out, `test_exec`, `test_steal`, and four
other tests of waking still passed; `test_steal`
`/steal_wakes_blocked_loop` now fails.

## FIXED (main), fcontext builds only: on macOS a proc's exit blocked every signal in every thread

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
spread whatever mask the loop's thread had.  lts/2.9 and lts/2.1 have
the same code.

This entry is about a build whose fibers run on fcontext, which on
macOS is the default.  Through v2026.12.31 the default on x86-64 was
ucontext.  On a ucontext build the entry "on a macOS ucontext build
every fiber switch blocks every signal in every thread" below applies,
and the masks are still lost.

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
On macOS the same calls cost time too: 200,000 procs spawned and
ended on one loop took 3.89 to 3.94 us each before and 3.62 to 3.70
after when they returned, and 4.20 to 4.26 before and 3.65 to 3.72
after when they called `xtc_exit_self` (an 8-CPU arm64 host that was
not otherwise idle, the best of five rounds in each run, six runs of
each build interleaved).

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
with the fix.  On glibc the old library passes it (30 of 30): its
`setjmp` saved no mask, so there was nothing to tell apart.  So that
the test holds the property on Linux as well, the proc also opens
`SIGUSR2` before it ends and a hook that runs after the unwind
requires it to be open still.  An unwind made of `sigsetjmp(buf, 1)`
and `siglongjmp`, which puts back the mask saved at the proc's entry,
fails that on glibc 30 of 30.  The test is skipped, with the reason,
on a macOS ucontext build.

Not fixed by this change: a contained fault, which did the same (the
next entry), and a macOS ucontext build (the entry after it).

## FIXED (main), fcontext builds only: on macOS a contained fault blocked every signal in every thread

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
loop's thread had at the arm.  lts/2.9 and lts/2.1 have the same
code.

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
  the handler refuses to resume it without.  Measured: a frame with
  4168 bytes left is honoured and one with 4104 is not, where the
  previous release honoured one with about 1300.  A proc that arms
  deep in a small stack (the minimum is 16 KiB) can meet this.
- A frame armed while the proc runs on a stack other than the one
  libxtc gave it.  No test reaches this one.

Every other platform keeps `sigsetjmp(buf, 1)` and the jump from the
handler.
Where it was checked, `siglongjmp` changes the calling thread's mask
only: run on glibc, read for musl, FreeBSD, and illumos, and not
checked for the other BSDs.

The header's macro did not change, and the fix is in the library
alone: a program compiled against an older `xtc_recovery.h` gets it
from the new library without being recompiled.  Checked with a
program compiled against the previous release's headers and linked,
statically, with the fixed library: no contained fault changes
another thread's mask.

An application's own fault handler, installed over the guard's, sees
one difference on macOS.  The guard's handler used never to return
from a fault it contained; now it does.  A handler that calls the
guard's and then simply returns works as before.  One that calls it
and takes its return to mean "not handled" (and then exits, aborts,
or re-raises) now ends a process whose fault had been contained:
measured, exit where the previous release contained.  Such a handler
must return after calling the guard's.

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
each arm, and every proc arms the frame it is given.  With 200,000
procs spawned and ended on one loop, a proc that returned took 3.88
to 3.93 us in the previous release, 3.63 to 3.65 with the exit fix
alone, and 3.77 to 3.86 with this (the same host and method as the
entry above, six runs of each build interleaved, on a host that was
not idle).  So this gives back most of what the exit fix gained for a
proc that returns; one that calls `xtc_exit_self` took 4.19 to 4.24
before and 3.79 to 3.88 now.  A macro that expanded to
`sigsetjmp(buf, 0)` on macOS would drop the two system calls
`sigsetjmp(buf, 1)` makes there: in an earlier run of the same kind
it measured 3.51 to 3.56 where the macro as it is measured 3.79 to
3.83.  It is not done, because a program compiled with it and run
against an older library would make the rejected jump.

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
are skipped as before, and `/fault_recovery_unpoisons`, which
contains a fault under it, passes through the new path.

The x86-64 half of the macOS change was run only under Rosetta 2 on
an arm64 host, where the fault tests pass.  Through v2026.12.31 an
Intel Mac had the next entry's defect in any case.

## FIXED (main) for the default build, OPEN where ucontext is chosen: on a macOS ucontext build every fiber switch blocks every signal in every thread

**Status:** on main, after v2026.12.31, a default macOS build no longer
uses ucontext on either architecture (below); that release and every one
before it have the defect on x86-64.  Still open on main for a build
configured `--with-coro=ucontext` and for the single-file
amalgamation, and open on lts/2.9 and lts/2.1.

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

The builds that had it: macOS on x86-64 by default, so every Intel
Mac (libxtc had no fcontext for Mach-O on x86-64); either
architecture when configured `--with-coro=ucontext`; and the
single-file amalgamation on macOS, which always uses ucontext.  A
default build on Apple silicon has used fcontext since 1.23.1 and
does not have it.

Measured on macOS 26.7 on arm64, with the main thread's `SIGTERM` open
and one loop on a second thread that has every signal blocked.  On a
`--with-coro=ucontext` build the main thread ended with every signal
blocked after a proc that only returned, after one that yielded a
hundred times and returned, and after each kind of exit.  An x86-64
build of the same tree, which takes ucontext by default, did the same
when run under Rosetta 2 on that host.  On CI's x86-64 macOS runner the
same tree's `test_thread_sigmask` got none of its 200 signals on the
main thread.

Nothing libxtc does after `swapcontext` can put the other threads'
masks back.  The cure is to not switch fibers with it.
`src/os/asm/fctx_x86_64_sysv_macho.S` is an fcontext for Mach-O on
x86-64: the instructions and the saved-context layout of the ELF
file, in the Mach-O assembler dialect.  `src/inc/coro_select.h` now
picks fcontext on macOS x86-64 as it does on arm64, so a default
macOS build makes no `swapcontext` call.

Run as an x86-64 build under Rosetta 2 on an arm64 host, since no
Intel Mac was to hand: the library imports no `swapcontext`; none of
the nine ways a proc can end changes the main thread's mask, where
all nine did on that build before; a `SIGTERM` handler on the main
thread runs after a fiber has run; `test_proc`'s two mask tests,
which skip on ucontext, run and pass 200 of 200 each;
`test_thread_sigmask` sees its 200 signals on the main thread in 20
of 20 runs, where it saw none; and `test_fctx`, the test of the bare
primitives, which was a skip on macOS, passes 30 of 30.  Rosetta 2
translates the instructions and builds the signal frames itself, so
those runs say nothing of a real processor or the x86-64 kernel.  CI's
x86-64 macOS runner then ran the whole suite once on this substrate and
passed: the two mask tests run, `test_thread_sigmask` gets its 200
signals on the main thread where the release before got none, and the
contained-fault, stack-guard, and floating-point-state tests pass.

A build that still chooses ucontext on macOS keeps the defect: an
application on it cannot keep a signal open in any thread once a
fiber has run, so a signal handler does not run.  Two ways of taking
a signal do not need it open, and both received a process-directed
`SIGTERM` on the arm64 ucontext build after a fiber had run, where a
handler on the main thread did not: `sigwait` on a thread of the
application's own, and a kqueue `EVFILT_SIGNAL` filter.

`test_thread_sigmask` printed "SKIP: no signals were delivered
(timing)" when none of its 200 signals reached the main thread.  On
the arm64 ucontext build that is what this defect produces every
time, and timing has nothing to do with it.  The test now fails in
that case, except on a macOS ucontext build, where it skips and says
why.

## FIXED (main): a kill of the process that runs xtc_app_shutdown left the app running

`xtc_app_shutdown` may be called from a process on the app's loop (on
a single-loop app, from any process that is not one of its children).
It parks while it waits for the children.  A kill of the caller during
that wait unwound it out of the shutdown: the supervisor was never
stopped, the loop never halted, and a second shutdown is refused, so
`xtc_app_run` did not return.  A child that ends the processes it owns
when it takes `XTC_APP_SHUTDOWN_MSG`, which is what `xtc_app.h` tells
such a child to do, kills a request process that called the shutdown
in just that way: the app ran on for good, 3 of 3 runs.  This is older
than the give-up drain (the entry below); 2.9.1 does the same.  With
the give-up drain it reached one more case: a shutdown that had taken
over a give-up's drain and was then killed left that drain with no
bound.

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

## ADDED (main): a supervisor that gives up can drain its children first

davros report 68.  When a supervisor's restart budget ran out it killed
its remaining children at once and exited, and an app whose root it was
stopped its loop in the same millisecond, with `xtc_app_run` returning
`XTC_OK` as after a stop.  A child had no chance to end what it owns.
A process a child spawned that is not itself a child (a request
process of a listener) was neither told nor killed: it was still
parked when the loop stopped and was freed without unwinding (the
entry "a process freed with its loop does not unwind" below).  The
report's probe has one such process in `xtc_reg_whereis_wait`: it
never left its wait, 5 of 5 runs.

The report offers three shapes.  The first two are a notice on the
supervisor's fiber: a give-up callback, or a "no restart follows" field
on `on_child_down`.  The hook may not park, and the supervisor then
stops its children and the loop.  The only time another fiber gets in
between is the supervisor's wait for a child that was still alive to
finish its cleanup: about a millisecond in the probe, and none when no
other child is alive.  A variant of the report's probe acts on such a
notice from the `on_child_down` call that the give-up follows, 10 runs
of each:

- setting a flag that the waiter re-reads every 100 ms, as the report
  describes: the waiter answered in 0 of 10, with another child alive
  or without;
- killing the waiter: it answered in 0 of 10 (a killed process does
  not reach its reply), and unwound in 10 of 10 with another child
  alive and in 0 of 10 without;
- sending a message to a waiter parked in `xtc_recv`, a wait that a
  message ends, which the report's registry wait is not: it answered
  in 10 of 10 with another child alive, in 0 of 10 without, and in 0 of
  10 with another child alive when its answer parked for 2 ms on the
  way.

So a notice helps only a process that can be woken from outside, only
when some other child happens to be alive, and only if it is done
within that child's cleanup.  An application cannot set any of the
three.  Something has to hold the supervisor while the others finish,
for a time the application chooses, and only a child can.  So the
library takes the third shape, and as an option:

`xtc_sup_opts_t.give_up_drain_ns`, when positive, makes a supervisor
that gives up send every live child `XTC_APP_SHUTDOWN_MSG`, the request
`xtc_app_shutdown` sends, restart nothing more, and wait up to that
long for them to end, serving its mailbox meanwhile.  Then it stops as
before: a child still there is killed.  `xtc_sup_stop` and
`xtc_app_stop` end the drain at once, and `xtc_sup_add_child` returns
`XTC_E_STATE` while it lasts.  An `xtc_app_shutdown` that arrives
during the drain, or the one a signal starts, takes it over: the
static children are asked again and get the shutdown's `drain_ns`,
whichever of the two bounds is the shorter; a give-up that comes after
the shutdown has begun is taken over in the same way, and a dynamic
child is killed at the shutdown's stop, as always.  (Without that the
supervisor killed them at its own bound while the shutdown was still
waiting, and the shutdown reported them as drained: a give-up bound
of 1 s, a 30 s shutdown, and a child that needs 1.5 s gave a child
killed at 1 s and a report of 2 drained, 0 forced.)  An app whose root
supervisor gave up with the option set returns `XTC_E_RESOURCE` from
`xtc_app_run`, the code a nested supervisor already exits with, so a
caller can tell a give-up from a stop.  A child that already handles
the drain request needs no new code.  With the probe's listener
ending its request on that message, the waiter answers in 10 of 10
runs.

This is also what an Erlang/OTP supervisor does at its restart
intensity: it terminates, and termination sends each child the
shutdown exit signal and kills it only after the shutdown time in its
child spec (at once only for a spec that says `brutal_kill`).  The
immediate kill for every child was libxtc's own.  It stays the
default, because a child that is asked to finish and one that is
killed are different things to an application that was written
against the kill, and because the return value of `xtc_app_run`
changes with it: an
`xtc_sup_opts_t` of the v2026.12.26 size, or one that leaves the field
0, behaves as before in both.  `xtc_sup_opts_t` grows from 72 to 80
bytes.

`/m10/sup/give_up_drain` and `/m10.5/app/giveup_drain` cover a child
that finishes, one that ignores the request and is killed at the
bound, a stop during the drain, an `xtc_app_shutdown` during it that
is shorter than the drain and one that is longer (from a thread and
from `SIGTERM`), a nested supervisor, the option off, and a caller
built before the field.  `test_sim_sup_strategy` checks under DST that
every child alive at a give-up is asked before any is stopped, that a
deaf one is stopped at the bound, and that a drain a shutdown took
over ends at the shutdown's stop (planted as 294, 295, and 296).

Not covered, and stated in the header and the man pages:

- A nested supervisor (`xtc_sup_child_main`) that is in a give-up
  drain of its own is not taken over by a shutdown.  It stops its
  children at its own bound: with a bound of 300 ms, a grandchild that
  needs 1 s, and a 30 s shutdown, the grandchild is killed 300 ms after
  it was asked.
- Only an exceeded restart intensity drains.  A supervisor that stops
  itself because a group restart could not finish (a sibling it killed
  is still there after the 5 second cleanup wait, or a respawn failed)
  kills its children at once, and as an app's root returns `XTC_OK`
  from `xtc_app_run`.
- A child cannot tell a give-up from an ordinary shutdown: the message
  is the same.  Only `xtc_app_run`'s return says it, afterwards.

Not done: a callback at the give-up (the report's first shape).  It
would tell an application the reason a moment before the drain request
does, and nothing uses that yet.

## FIXED (main): xtc_app_destroy waited 5 seconds for a supervisor that could not exit, then leaked it

davros report 69.  `xtc_app_destroy` joined the root supervisor for up
to 5 seconds before it freed the loop.  The supervisor exits on its own
fiber, and only that exit ends the join and releases the supervisor's
half of its handle.  When no thread ran the app's loop any more and the
supervisor had not exited, the join could not end: the destroy took its
whole 5 seconds, then freed the loop, and the supervisor's process with
it, and left the handle allocated (684 bytes in 5 allocations with one
child, which LeakSanitizer reports).  That is every app destroyed
without a completed run: one started and never run (a caller whose
next step after `xtc_app_start` failed), with or without an
`xtc_app_stop`, on one loop or on an executor; one run on a loop that
was stopped before its first step; and one whose loop was stopped
under the live supervisor with `xtc_loop_stop`.  The report's probe
has three of these (never run, stopped and never run, a loop stopped
before its first step) and measured 5000 ms in each, 5 of 5 runs.  A
variant of it measured the same 5000 ms and 684 bytes for the other
two, the executor and the loop stopped under the live supervisor.

When the app owns its loop or executor and no thread is running it,
`xtc_app_destroy` now tries the join once and, if the supervisor has
not exited, frees it after the loop.  Nothing else can hold it: its
process is freed with the loop, unrun, like any other still there
(the entry "a process freed with its loop does not unwind" below).  A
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

Not fixed: a nested supervisor (`xtc_sup_child_main`) whose loop is
stopped under it.  It is a process like any other on the loop, freed
without unwinding, and its handle is its own to free at its exit,
which never comes: 716 bytes in 5 allocations for each, with one
child, which LeakSanitizer reports.  The root's handle no longer
leaks beside it, and the destroy no longer waits.

`/m10.5/app/destroy_unrun` destroys an app in each of seven such
states, bounds each destroy at 1 second, and requires the allocation
auditor to find nothing left.  It fails before (5000 ms in all seven;
5 allocations left in five of them, and 6 in the two whose loop was
stopped inside a child-cleanup wait) and passes now.  The same code is
in 2.9.

## FIXED (main): a crash with the allocator's lock held wrote no backtrace on Linux

The crash handler `xtc_crash_handler_install` installs takes its C
backtrace with `backtrace()` on glibc.  The first `backtrace()` call
in a process loads libgcc_s with `dlopen`, and `dlopen` allocates.
When that first call was the handler's, on a thread that held the
allocator's lock, the handler waited for the lock for good: the dump
ended at its banner, with no frame, and the process stayed until
something else killed it.  Those are the crashes a backtrace is most
wanted for: a fault inside `malloc` or `free` on a corrupted heap, and
the `abort()` glibc makes from one of `free`'s own checks (a double
free).  Every release with the crash handler had this, from 0.6.0 on;
lts/2.9 and lts/2.1 have the same code.

Measured on glibc 2.40 with a program whose main thread allocates and
frees in bursts while another thread sends it a `SIGSEGV`, 200 runs:
every frame written in 19, none in 181.  With the fix: every frame in
200 of 200.

`xtc_crash_handler_install` now takes one backtrace itself before it
installs the handler, so the library is loaded by then and the
handler's capture allocates nothing (counted: 8 allocator calls in
the first capture of a process, 0 in the second).  The compiler's
unwinder, which musl and the BSDs use, makes no such first call
(counted on glibc and on FreeBSD 15.1: 0 allocator calls and, on
FreeBSD, 0 system calls in the first capture), so the extra capture
changes nothing there.  libunwind, macOS, and musl were not measured.
On Windows the handler's own capture is unchanged.

`test_dump` `/dump/allocator_lock_held` frees a chunk twice in a
process with two threads, so that glibc aborts inside `free` with the
arena's lock held, and requires one line for each frame the dump
counts.  It fails on the old library every time (30 of 30: the dump is
glibc's message and the banner) and passes 1000 of 1000 with the fix.
It runs on glibc only.

Not fixed: what the handler does after the backtrace (the next entry),
and on FreeBSD the system unwinder can itself allocate (the entry
after it).

## OPEN: a forked callback that makes a loop can spin for good if the parent was starting loops

**Status:** open on main, lts/2.9, and lts/2.1; documented, not fixed.

The library keeps a table of the loops that host procs, and a counter
that is odd while a thread changes it.  A lookup that finds it odd tries
again until the change is done.  When one thread of a program forks
while another is in such a change (a loop's first proc, or the
destruction of a loop that had one), the child gets the odd counter but
not the thread, so its first `xtc_proc_spawn` never returns and uses a
whole CPU.  It concerns a child of `xtc_osproc_spawn` that runs a
callback and a child of `xtc_xproc_spawn`, which always makes a loop, and
the child of a program's own `fork(2)`.  A parent whose loops all have
their first proc before it forks, and that destroys none meanwhile, does
not meet it.

Measured with 4 threads that do nothing but start and destroy loops: 4
of 1,786 callback children hung on io_uring and 1 of 2,000 on epoll; on
2026.12.31 2 of 2,000 and 1 of 2,000; on lts/2.9 4 of 1,670 and 1 of
2,000.  On lts/2.1 no callback child of 4,000 did, and 3 of 24,000
children of a plain `fork(2)`.  Each of the 8 stacks taken was in that
lookup (`__lt_find`).  By reading, the table's lock can be copied held
in the same way.

What to do today: start the loops before the first such child, or use a
form whose child is a fresh image (`opts.argv`,
`xtc_xproc_spawn_entry`), which has none of this.  Where neither is
possible, bound the wait for the child's first message and replace a
child that does not send it.

## OPEN: a crash with the allocator's lock held can leave the process stopped in its handler

**Status:** open on main, lts/2.9, and lts/2.1; documented, not fixed.
On main it is down to a crash inside the application's own call to
`malloc` or `free`: an allocation made through libxtc, and a fault under
one of libxtc's locks, get a listing that waits for nothing (see "a fault
raised under one of libxtc's own locks was contained", above).

After the banner and the backtrace, the POSIX crash handler lists the
loops and the procs with `xtc_inspect_loops` and `xtc_inspect_procs`.
Both allocate a buffer and take the loop registry's and the proc
tables' locks.  When the faulting thread already holds the allocator's
lock (a fault inside `malloc` or `free`, the `abort()` from a double
free) or one of those locks, the handler waits for it for good.  It
has written its frames, but it never reaches the re-raise: the process
does not exit and writes no core.  The faulting thread stays in the
handler and the other threads run on until they need the same lock.

Measured on glibc 2.40 with a `SIGSEGV` delivered while the thread was
inside `malloc` or `free`: 183 of 200 runs were still there 2 seconds
later, and one left alone was still there after 25.  On FreeBSD 15.1,
61 of 264 were still there after 5 seconds.  The listing has
allocated since the handler was added in
0.6.0 (the proc listing's buffer; the loop listing's since 1.56.0), by
reading the history, not by running those releases.  xtc_dump(3) and
xtc_dump.h said that the re-raised signal still yields a core, and
that the listing may be skipped; neither was true of this case, and
both now say what happens.

What to do today: bound the wait in whatever supervises the process.
The handler writes its banner to standard error before anything can
block, and on main an `xtc_xproc` child ends the channel to its parent
before that, so the supervisor learns of the crash at once; give the
process a few seconds to exit by itself and then send `SIGKILL`.  A
watchdog that only waits for the crashed process to exit waits for
ever.

The Windows handler does not have this: its listing
(`__xtc_proc_crash_walk`) allocates nothing and gives up on a lock it
cannot take.

## FIXED (main): a gcc `-fsanitize=address` build on FreeBSD could not be linked

davros report 65.  `dist/configure` took the execinfo backtrace tier
wherever `<execinfo.h>` exists and `backtrace()` links, and
`src/os/os_backtrace.c` then calls `backtrace_symbols_fd()` as well.
FreeBSD keeps both in libexecinfo, not in libc, so a plain build found
neither and used the compiler's unwinder.  An AddressSanitizer runtime
exports a `backtrace` of its own, so a sanitizer build took the tier on
the strength of that one, and nothing on its link line had
`backtrace_symbols_fd()`.  With gcc no program could link against that
libxtc.a (`undefined reference to backtrace_symbols_fd`); with clang it
linked only because clang's driver adds `-lexecinfo` to a sanitizer
link.

configure (and meson.build) now take the execinfo tier only when both
functions link, and never on FreeBSD, NetBSD, OpenBSD, or DragonFly.
All four builds of the report (gcc and clang, with and without
`-fsanitize=address`) use the compiler's unwinder with `dladdr`, link,
and pass `test_backtrace`; a program that installs the crash handler
and faults prints all of its frames in each.

The report asked for a search of libexecinfo, so that every FreeBSD
build would take the execinfo tier.  That is not done, because the
crash handler must not allocate: a fault often comes from inside the
allocator, with its lock held, or from a corrupted heap.  FreeBSD's
`backtrace_symbols_fd()` allocates: one call for three frames made 13
`malloc`, 42 `calloc`, and 56 `free` calls, opened the executable, and
read its symbol table (FreeBSD 15.1, counted with DTrace).  With a
fault delivered while the thread was inside `malloc` or `free`, a
clang build on the execinfo tier wrote no frame in 66 of 200 runs (the
one examined was waiting in `calloc` for the allocator's lock), and
the same build on the compiler's unwinder wrote every frame in 200 of
200.  NetBSD, OpenBSD, and DragonFly carry
the same libexecinfo code (read, not run).  glibc, macOS, and illumos
format each line into a buffer on the stack and keep the tier.

For a consumer of libxtc.a on FreeBSD: no new library.  `Libs.private`
in xtc.pc (xtc-sim.pc for a sim build) is where a static consumer reads
the libraries libxtc.a needs, and it is unchanged: `-pthread -lrt
-lpthread` for a plain build without TLS.

What the FreeBSD dump does without: `dladdr` names only what is in the
dynamic symbol table, so a frame in a static function, or any frame of
an executable not linked with `-rdynamic`, prints as an address (or as
the nearest exported symbol plus an offset), where libexecinfo would
have read the name from the symbol table.  `addr2line -f -e program
address` resolves it for an executable linked at a fixed address; for
a position-independent executable or a shared object, subtract the
object's load address from the printed address first.  A plain FreeBSD
build never had those names;
only the sanitizer builds change tier, and of those only clang's
could be linked before.

Still open on FreeBSD: the system unwinder itself calls `malloc` when
it replays a `DW_CFA_remember_state`, which gcc emits and clang, in
these measurements, did not.  A gcc-built program that faulted inside
the allocator lost its backtrace in 45 of 200 runs, and in 50 of 200
before this change, which does not touch that path; clang-built, 0 of
200.
libexecinfo's `backtrace()` is the same unwinder, so the other tier
would not avoid it.

`test/dist/test_backtrace_tier.sh` answers configure's two checks
through its cache variables and reads the decision, on any host:
`backtrace()` alone does not take the tier, and a FreeBSD host never
does.  It fails on the old configure.  The failing build itself needs
FreeBSD and gcc with a sanitizer, which no CI job has.

## FIXED (main): a waiter freed with its loop was woken after the free

davros report 67, and what its probe led to.  A process still on its
loop when the loop is finalized (`xtc_loop_destroy`, and so
`xtc_exec_destroy` and `xtc_app_destroy`) is freed without unwinding:
its fiber never runs again.  Two library waits keep a heap node linked
outside the process while it is parked, and unlink it from a scope
finalizer, which therefore never ran:

- `xtc_send_wait` links the sender on the target's mailbox.  With the
  sender on one loop of an executor and the full mailbox on a loop
  finalized later, the target's teardown woke the sender through its
  freed task.  A migratable sender that a third loop had stolen was
  woken through that loop: with it finalized first, the wake was a
  write into the freed loop's inbox (`__inbox_stack_push`).
- `xtc_reg_whereis_wait` links the waiter on the registry.  A
  registration of that name after the loop was gone, on a registry that
  outlived it, did the same.

Each is a heap-use-after-free under AddressSanitizer in every run (in
`notify_give_locked`; the stolen sender's in `__inbox_stack_push`), and
each also leaked the node, its notify, and for `xtc_send_wait` the
target's 2104-byte process struct, which the node pinned.  The same
code is in 2.9.

The teardown now closes what a process it frees left open, newest
first: an open scope runs the finalizers the library deferred for its
own wait state (these two) and is freed, and nothing of the caller's
runs.  `xtc_exec_destroy` does this for all of its loops before it
finalizes the first, so the order of the loops does not matter.  A
registry destroyed while a waiter is still listed on it keeps its
emptied struct until the last such waiter has unlinked, so it may be
destroyed before or after the loop (a waiter killed after
`xtc_reg_destroy` used to lock the freed registry).  A process that
did unwind is not touched: its exit emptied its registry and took it
out of the table.  `/m8/proc/send_wait_exec_destroyed`,
`/m10.5/reg/reg_whereis_wait_loop_destroyed`, and
`/m8/scope/scope_loop_destroyed` fail before and pass now, without a
sanitizer as well (the allocation auditor counts what was left), and
`test_sim_send_wait` checks it per seed (planted as 293).
`/m8/proc/send_wait_exec_destroyed_stolen` is the stolen sender; it
fails before only under AddressSanitizer.

## BY DESIGN: a process freed with its loop does not unwind

davros report 67.  The scope finalizers (`xtc_scope_defer`, an
`xtc_bracket` release), the recovery records
(`xtc_proc_recovery_track` and its siblings), and the
`xtc_proc_at_exit` hooks of a process still on its loop at
`xtc_loop_destroy`, `xtc_exec_destroy`, or `xtc_app_destroy` do not
run, wherever the process is parked (a receive, a sleep, a lock, a
notify, a descriptor wait, a registry or mailbox wait, the blocking
pool): 0 of 1 each in all 32 combinations of eight parks and four
teardown paths, against 1 of 1 when the process is killed first.  What
they would have released stays held, and a sanitizer's leak check
reports it.  They are written to run on the process's fiber, with the
process current and able to park; at the destroy there is no fiber to
run them on, the objects they release may already be gone, and a
finalizer of one loop that wakes a fiber of a loop already freed would
turn a leak into a use-after-free.  So the library frees only what is
its own (the entry above), and reports the rest: one line at debug
level per loop, with the number of processes, recovery records, open
scopes, and at-exit hooks that did not run.

What an application does: end such processes before the loop stops.
Tell each to return, or kill it with `xtc_exit_pid_timeout`, and wait
until it has left (a DOWN from `xtc_monitor`, `xtc_proc_info` no longer
finding the pid, `xtc_sup_join`).  `xtc_app_shutdown` does this for an
app's static children only; a process a child spawned (a request
process) is the child's to end when it takes the shutdown message.  A
process parked in `xtc_blocking_run` defers a kill until its function
returns: wait for it.

Not fixed: a process freed while parked on a synchronization object of
the application's (`xtc_notify_wait`, `xtc_sem_acquire`,
`xtc_amutex_lock`, an `xtc_arwlock`, `xtc_barrier_wait`,
`xtc_gate_drain`, a channel, a future, an `xtc_lwlock`, the lock
manager) is still queued on it, through a wait record that names its
task, and so is a coroutine, which has no recovery registry, parked in
`xtc_send_wait` or `xtc_reg_whereis_wait`.  After the destroy such an
object may only be destroyed; signalling, posting, unlocking, sending
on, or completing it wakes the freed fiber.  Measured for
`xtc_notify_signal` and `xtc_amutex_unlock` (a heap-use-after-free
under AddressSanitizer, 2.9 included); the others keep the same kind
of record and are listed from reading the code.  Closing that, and
running the finalizers themselves, needs
the processes unwound on their own fibers before any loop is freed, a
change to what a destroy does that is not made here.

## FIXED (main): an `xtc_tnt` shard examined every Isolate slot on every tick

A shard's tick walked all `slot_count` slots of every Isolate type
looking for READY ones, with a division per slot to wrap its cursor,
and the shard walked them again to decide whether to park.  The cost
did not depend on how many Isolates had anything to do.  Isolates
that wait for I/O are never READY (a completion calls the handler
directly), so a server's tick found nothing and still paid for every
slot: examples/08_tnt's echo server, with 4096 slots, spent 69% of its
cycles in that walk at one connection, and no round trip could finish
in less than one walk, about 99 microseconds.

Each type's arena now counts its READY slots.  A tick skips an arena
with none, stops its pass once no slot ahead of it can be READY, and
the park test reads the counts.  The order in which handlers run is
unchanged: the pass still starts at the cursor, and only a pass that
the budget ended moves it, to the same slot as before.  A program
that sends, spawns, yields, waits, and exits at random across three
types with different budgets ran its handlers in the same order on
both libraries for 600 seeds.  Built with `--enable-diagnostic`, a
shard recounts after every pass and aborts on a difference.

Measured on a 2-socket 112-core x86-64 Linux host, turbo off, with the
08_tnt echo server on nine cores and a closed-loop load generator on
nine others, 64-byte messages, five 30 s runs per point with the two
libraries interleaved (median, and the paired change with its range):

| shards x connections | before | after | change | p50 before -> after |
|---|---|---|---|---|
| 1 x 1 | 9.93k round trips/s | 40.6k | +310% (+306 to +311) | 99.3 -> 24.3 us |
| 1 x 8 | 30.0k | 62.6k | +107% (+61 to +125) | 283 -> 126 us |
| 1 x 64 | 62.3k | 67.6k | +8.5% (+7.1 to +19.2) | 1024 -> 942 us |
| 8 x 1 | 9.86k | 39.8k | +303% (+297 to +309) | 99.3 -> 24.6 us |
| 8 x 8 | 78.9k | 310k | +293% (+288 to +293) | 100 -> 25.3 us |
| 8 x 64 | 265k | 489k | +84% (+79 to +106) | 209 -> 129 us |
| 8 x 512 | 482k | 534k | +10.9% (+8.4 to +13.5) | 1040 -> 950 us |

The same library against itself moved by 0.2% at 1 x 1 and by up to
2.7% at 8 x 512.  At 1 x 8 and 8 x 64 the old library settles on two
or three walks per round trip from run to run, which is the wide range
there.  With 512 or more connections on one shard another cost
dominated and this change did nothing (-0.6% to -0.2%, inside the
noise; the next entry).

The count is not free.  Where every Isolate is READY on every tick
nothing is skipped and the bookkeeping is all cost, about 1 ns a
handler call: 4096 Isolates that yield every turn took 27.2 ns a turn
before and 28.4 after (+4.4%), and 4096 that each pass a message to
the next, 39.2 and 40.3 (+2.8%).  With one of 4096 READY per tick a
turn fell from 27.4 us to 2.64 us.  (One pinned core of a 48-core
x86-64 Linux host, five runs each, every run within 0.2 ns of its
median.)

Planted bugs 289 (`TNT_READY_UNCOUNTED`: a delivery marks an Isolate
READY without counting it, so it never runs), 290
(`TNT_CURSOR_REWIND`: the cursor goes back after a pass the budget
ended, so Isolates past the budget never run), and 292
(`TNT_PASS_AHEAD`: the pass takes a slot made READY ahead of it for
one behind it, ends early, and an Isolate that is READY ahead of it
never runs) are each caught by `test_sim_tnt` at its first seed, on a
build without the recount.  The test gained a bound on how long a
queued message may wait, more always-READY Isolates than their budget,
a check of the order two slots are served in, an Isolate woken behind
the pass and one that stays READY ahead of it, and the count's three
updates outside a pass: an init that fails, and a timer's turn that
finds mail queued and returns to waiting for a message or for I/O.

## FIXED (main): an `xtc_tnt` shard spawned a proc for every I/O operation

Every staged recv, send, and close was carried out by a courier proc
spawned for it, which exited after the one operation: a spawn and an
exit per operation.  A thread also keeps only 64 fiber stacks for
reuse, so a shard with more than 64 operations in flight (more than 64
connections waiting in a recv) mapped and unmapped a stack for most of
them; with several shards those calls queue on the process's
address-space lock.  The 08_tnt echo server did 62k round trips a
second with 64 connections on one shard and 29k with 512, and eight
shards did 482k at 512 connections and 36k at 4096.

A courier that has posted its completion now waits for the shard's
next operation; the shard spawns one only when none is waiting.  A
shard therefore holds as many couriers as it has had operations in
flight at once, which is what it held at its peak before, and no more.
Couriers that have had no operation since the last check are let go:
the shard checks at most every 100 ms, before each park and every 1024
ticks, and a courier goes at the second check after its last
operation.  Measured, that is 0.2 s after a burst on a shard that
keeps running and 0.4 s on one that parks (it parks 200 ms at a
time).  The change is inside `src/orc/tnt.c`; nothing else that
spawns pays for it or gains from it.

Measured as in the entry above (same host, same runs, the libraries
interleaved; this change alone against the old library):

| shards x connections | before | after | change | p50 before -> after |
|---|---|---|---|---|
| 1 x 64 | 62.3k round trips/s | 75.5k | +23% (+19 to +31) | 1.02 -> 0.84 ms |
| 1 x 512 | 29.3k | 74.4k | +150% (+144 to +156) | 17.3 -> 6.8 ms |
| 1 x 4096 | 27.4k | 59.0k | +117% (+108 to +122) | 149 -> 69 ms |
| 2 x 512 | 39.1k | 160k | +311% (+229 to +319) | 13.1 -> 3.1 ms |
| 4 x 512 | 65.9k | 316k | +373% (+324 to +406) | 7.9 -> 1.6 ms |
| 8 x 512 | 482k | 604k | +23.5% (+22.0 to +26.7) | 1.04 -> 0.84 ms |
| 8 x 4096 | 36.5k | 613k | +1529% (+1495 to +1599) | 112 -> 6.6 ms |

It also helps below 64 connections a shard, where no stack was being
mapped, because the spawn and exit are gone: 1 x 1 and 8 x 8 +3.2% and
+3.4% (every run above the old library's).  With both this and the
READY count: 1 x 1 43.7k round trips a second (p50 22.5 us), 8 x 64
613k, 8 x 512 678k, 8 x 4096 625k.

Memory: the peak is unchanged, and the dips are gone.  A connection
waiting in a recv holds a courier, with its 64 KiB stack and guard
page, in both libraries, so 4096 idle connections on one shard are
32.4 MiB resident and 8268 mappings before and 33.0 MiB and 8268
after (the 0.6 MiB is each courier's wake-up object).  Peak resident
memory over the 30 s runs above: 33.2 MiB before and 33.4 after at
1 x 4096, 35.1 and 34.2 at 8 x 4096.  Under load the old library,
unmapping a stack on every operation, sat lower between its peaks
(20.0 to 25.6 MiB and 1013 to 4154 mappings in three samples, 8 s
into a 4096-connection load); the new one stays at 33.6 to 33.9 MiB
and 8268.  Once the connections close both are back to 207 mappings.
(The idle and under-load figures are from a 48-core x86-64 Linux
host, three runs each.)

Two alternatives were measured first, in three 10 s runs each, against
the same points and an earlier version of the reuse (it released idle
couriers only when the shard parked).  Raising the thread's stack pool
from 64 to 4096 stacks removes the mapping and not the spawn: 1 x 512
+104% (the reuse: +150%), 8 x 512 -2.9% (+20%), 1 x 64 +7.5% (+33%),
and it changes what every thread of every program may keep.  Giving
couriers a small stack made every point worse (1 x 64 -52%, 8 x 512
-94%): the pool keeps stacks of the default size only, so a courier
with its own size maps one on every operation.

`test/tnt/test_tnt_courier.c` runs 96 echo connections for 30 rounds
and counts the couriers through `xtc_inspect_procs`: 96 distinct
couriers with the reuse, 2881 without; then that none is left once the
connections close, on a parked shard and on one a yielding Isolate
keeps running, and that a stop with idle and waiting couriers frees
them (under LeakSanitizer).  Not reachable under the simulator, which
does not model socket I/O, so there is no planted bug for it.

## FIXED (main): `xtc_tnt_stop` was lost until the system was fully up

`xtc_tnt_run` blocks, so a program installs its signal handler before
it calls it, and the handler's `xtc_tnt_stop` can come at any point
from then on.  Two stretches lost it.  Until `xtc_tnt_run` had built
its shards and published the runtime, `xtc_tnt_stop` found no runtime
and returned.  From there until the executor's threads ran, the stop
reached the executor, and `xtc_exec_run` begins by clearing its stop
flag.  Either way the system came up and ran until the next stop.
Measured on the old library by making the stop at each allocation of
`xtc_tnt_run`'s start in turn: all 45 points before the publication
lost it, and 2 of the 4 after; and examples/08_tnt's echo server, sent
SIGTERM the moment its port accepted, kept running in 20 of 20 starts.
xtc_tnt(3) called `xtc_tnt_stop` safe from a signal handler and said
nothing of this.

A stop request is now kept until a run honors it.  `xtc_tnt_stop`
records the request before it looks for a runtime, and `xtc_tnt_run`
looks for a request after it has published one, so one of the two
sees the other.  A request made while the system starts stops it as
soon as it is up; one that comes before the shards have started also
keeps the boot Isolate from being spawned.  A request made
with no system at all makes the next `xtc_tnt_run` return `XTC_OK` at
once, having started nothing; that run uses the request up, and a run
that ends clears any request made during it, so the next one starts.
The shard, not only the caller of `xtc_tnt_stop`, now stops the
executor, from inside its run, which is what closes the second
stretch.

`xtc_tnt_stop`, `xtc_tnt_send_from`, and `xtc_tnt_spawn_on` read the
running system from any thread, and `xtc_tnt_run` frees it when it
returns, so a call still in progress then went on in freed memory.
With four threads that share one CPU calling `xtc_tnt_send_from` across
20 short runs, AddressSanitizer reported a use after free in 12 of 12
tries, and a plain build crashed in 12 of 12.  Each of the three calls
now holds the system while it uses it, and `xtc_tnt_run` waits for the
holders before it frees anything.  A call that finds no system holds
nothing, so callers that keep calling cannot delay the return.
`test_tnt_stop` holds an `xtc_tnt_spawn_on` at the allocation it makes
and stops the system there (`xtc_tnt_run` must not return meanwhile),
and runs the four `xtc_tnt_send_from` threads across 30 runs.
`xtc_tnt_stop` takes no lock and allocates nothing (atomic stores and
a `write` per shard and per loop) and preserves `errno`.

The same echo server on the new library: SIGTERM at start-up stops it
in 20 of 20 starts.  `test/tnt/test_tnt_stop.c` raises a signal whose
handler stops, before `xtc_tnt_run`, and then makes a stop at every
allocation of the start in turn (49 points on Linux with io_uring, 45
of them before the runtime is published);
it fails on the old `tnt.c` at the first of each.  Planted bug 291
(`TNT_STOP_UNLATCHED`) is caught by `test_sim_tnt` at its first seed.

`xtc_tnt_spawn_on` has the same window and is NOT changed: with no
system it spawns nothing and returns
`XTC_TNT_SPAWN_TYPE_NOT_ALLOCATED`.  xtc_tnt(3) and xtc_tnt.h gave
"main before xtc_tnt_run" as a place to call it from, which was never
true; they now say it is valid only while the system runs, and that
the place to spawn the first Isolates, and to start whatever will
call `xtc_tnt_spawn_on` or `xtc_tnt_send_from`, is the init of the
boot Isolate (`spec.boot_type`), which runs once every shard exists.
Keeping such requests for the next run was the alternative: it needs
storage that outlives a run that may never come, and it cannot report
a bad shard or type to the caller, who has returned by the time the
spec is known.

## FIXED (main): libxtc did not build on illumos

davros report 62.  `src/io/io_net.c` asserted that a whole `struct
sockaddr_storage` fits in the 128 bytes of an `xtc_net_addr_t`'s `sa`,
and sized a received sender's room, the send-side length check, and
`xtc_net_addr_get`'s copy by that struct.  It is 128 bytes on Linux,
FreeBSD, NetBSD, macOS, and Windows, but 256 on illumos and OpenBSD,
so the assertion failed and no illumos build of the library has
compiled since 2.9.0 (v2026.12.15, .17, .18, and .21 too), the release
that added the UDP batches.

The struct keeps its size; its 128 bytes are now the contract, in
xtc_net.h and xtc_net(3): they hold any `AF_INET`, `AF_INET6`, or
`AF_UNIX` address on every platform (the largest, `sockaddr_un`, is
110 bytes on Linux and illumos), the families the datagram batches
are for.  Every use is sized by `sizeof sa`, the Windows receive
path included, and the static assertion checks `sockaddr_in6` and
`sockaddr_un`.  A received sender gets 128 bytes of room: the kernel
writes no more than that, and when an address is longer it reports the
full length (Linux and illumos alike, measured with a 16-byte room), so
such an `addr` carries a `len` past 128, which `xtc_net_addr_get` and
`xtc_net_udp_sendn` refuse with `XTC_E_INVAL` rather than read past
`sa`.  Growing `sa` to 256 bytes was the alternative; it changes the
size of `xtc_net_addr_t` and `xtc_net_dgram_t` for every platform to
make room that no family a datagram arrives from needs.
`test_net_udp` `/m2/net_udp/udp_batch_unix` sends a batch from an
`AF_UNIX` datagram socket whose path fills `sun_path`, checks that the
receiver gets the whole address, replies to it as received, and that a
`len` of 129 is refused; a file-scope static assertion states the
contract on every platform.

## FIXED (main): `test_sim_netbatch` failed on illumos

Found with davros report 62: on illumos 22 or 23 of the 32 seeds ended
"run failed".  The test streams up to 296 KiB over an `AF_UNIX` stream
pair and assumed that a 2 MiB `SO_SNDBUF` and `SO_RCVBUF` hold it all,
because the simulator does not watch a kernel socket and a sender
parked on a full one is never woken.  illumos accepts the setting and
reads it back, but a non-blocking send gets `EAGAIN` once 128 KiB or
less is queued (21 KiB of small sends); the sender parked and the run
used up its step budget.
The library assumes no buffer size here, so the fix is in the test:
each reader now wakes its writer (`xtc_proc_wake`) after every read,
which is the writable edge a kernel poller would deliver, and both
pairs get 8 KiB buffers so the writers can fill them and park on
Linux too, not only on illumos.  The 1000-seed sweep passes, replayed,
on Linux and illumos; planted bugs 266 and 267 are still caught (seeds
4 and 0).

## FIXED (main): on Windows `xtc_fs_dio_align` answered 4096 where the volume says 512

davros report 61 found that on Windows some of its expert reads, on a
file opened `XTC_FS_READ | XTC_FS_DIRECT`, were served from its mapping
instead, and asked what parks a direct batch there.  None does.  In
davros's test every `xtc_aio_preadn` returned within a millisecond with
all of its bytes, and a probe that adds what the test lacks (the file
also mapped by the process, spans of up to 64 MiB, a refused submit
whose remainder goes to the pool) finished every batch as well.  The
fallbacks came from the cache running out of slots.  It sizes each slot
for the alignment `xtc_fs_dio_align` reports, and its test budgets
`(top-k + 1)` slots at a 4096 alignment.  On Windows the answer was
4096, a constant, so the budget held 3 slots; on Linux the same device
class reports 512 and the budget holds 7.  A batched prefill pins more
experts of one layer than 3, so the Windows runs fell back, and a Linux
build with the alignment forced to 4096 fails the same way.  The
budget's premise, that top-k + 1 slots leave room for every read, does
not hold for a batched prefill at any alignment; at 512 the test passes
only because the same bytes buy 7 slots.

`xtc_fs_dio_align` on Windows now asks the volume, as the statx query
does on Linux: `GetFileInformationByHandleEx` with `FileStorageInfo`
gives the logical sector size, which an unbuffered transfer's offset
and length must be whole multiples of, for `*off` and `*len`, and
`FileAlignmentInfo` gives the file system's buffer alignment for
`*mem`, raised to `sizeof(void *)`.  A handle for which either query
fails still gets 4096.  `xtc_fs_dio_alloc`, which aligned to a
hardcoded 4096, uses the same answer.  On a 512-byte-logical NVMe
volume the answer is 512 for the offset and length and 8 for the
buffer, where it was 4096 on every axis; with only that change,
davros's test passes on Windows (130 of 130, 7 slots).  The contract
is unchanged: the values describe what a direct transfer on the fd
would need, whether or not it is direct.  `XTC_FS_DIRECT` is still
accepted and ignored on Windows, so the open is buffered and any
alignment works on the descriptor itself; `xtc_fs.h` and `xtc_fs(3)`
now say both, and no longer give a reason for the ignored flag that
did not hold (`xtc_fs_open` has opened through `CreateFile` since 2.4).
`test_dio` (`/m1/dio/align`) checks on every platform that the answer
is a power of two no larger than 4096.

## FIXED (main): an offloaded read or write on Windows could move another's bytes

The blocking pool ran a Windows `xtc_aio_pread` or `xtc_aio_pwrite` as
a `_lseeki64` of the C run-time descriptor and then a `_read` or
`_write`.  The descriptor has one file pointer, which every pool job on
it shares, so two jobs at once could each seek before either read, and
one then read (or wrote) at the other's offset and reported the full
count.  `xtc_aio_preadn` runs one pool job per request on that path,
so a single batch raced itself.  It is the path every call takes under
`xtc_loop_set_aio_offload` or `XTC_AIO_FORCE_OFFLOAD=1`, and the path
for what the IOCP backend refuses.  Found by davros (report 60): with
the offload forced, 38 (buffered) and 51 (direct) of 270 reads of
16 KiB at random offsets came back with another offset's bytes (95 to
115 in libxtc's own runs of the same probe), and its expert cache
served wrong weights.

A pool job now reads and writes with `ReadFile` and `WriteFile` on the
descriptor's handle, the offset in an `OVERLAPPED`, as `xtc_fs_pread`
already did.  The `OVERLAPPED` carries an event of the job's own, with
its low bit set so that Windows queues no packet to the completion port
the handle may be associated with, and the job waits on it with
`GetOverlappedResult` when the handle answers `ERROR_IO_PENDING`.  The
MSVC shim of `pread` and `pwrite` for the library's tests did the same
seek and read, and does the same `ReadFile` now.  `test_aio`
(`/aio/offload_offsets`), in the MSVC set, writes and reads back 512
blocks of 16 KiB from 8 fibers on an offloaded loop; before the fix 445
of them came back wrong.  `/aio/offload_overlapped`, on Windows only,
does the same through a handle opened `FILE_FLAG_OVERLAPPED` that a
native read has tied to the loop's completion port; without the event's
low bit the loop takes the job's packet and crashes.

An offloaded Windows write on an `XTC_FS_APPEND` descriptor changed
with the fix: the CRT `_write` appended there, and `WriteFile` writes
at `off`, as the native IOCP path always did.  On Linux `pwrite(2)`
appends on such a descriptor on both paths.

On Windows a read or write of an `xtc_fs_open` descriptor still leaves
its file pointer at the end of the transfer, as a synchronous handle
does, so a program that mixes these calls with `_read` or `_write` on
one descriptor seeks first.  `xtc_fs(3)` said that `xtc_fs_pread` did
not disturb the pointer, and now says that it does.

## FIXED (main): a crash on Windows wrote no crash dump

davros report 64.  `xtc_crash_handler_install` returned `XTC_E_NOSYS` on
Windows, so a crash the fault guard does not contain (a fault on a plain
thread or a pool thread, one in a critical section, an `abort()` from a
failed assertion) printed nothing: no banner, no backtrace, and no loop
or proc listing.  davros installs the handler in every server and in
every isolated engine process, whose dump is the only record in the
server's log of why the engine died, and on Windows that log held only
the child's exit status.

On Windows the call now sets an unhandled-exception filter and a C
runtime `SIGABRT` handler.  The filter dumps the faults the guard's
vectored handler contains in a proc (an access violation, a misaligned
access, an in-page error, a divide by zero, an illegal or privileged
instruction) and a stack overflow.  It runs only for an exception no
handler took, so it composes with the guard in either install order,
and it then passes the exception on to the filter it displaced, so the
process still ends with the exception code as its exit status
(`0xC0000005`, which `xtc_xproc` reports as signal 11 in the DOWN).
`abort()` raises `SIGABRT` before it ends the process with `__fastfail`,
which no filter sees; the handler dumps there, then restores the default
action and calls `abort()` again, so the exit status stays `0xC0000409`.
The dump is the POSIX one (the banner names the POSIX signal, 11, 8, 4,
or 6) with a line naming the exception code and where it was raised.
It makes no heap allocation of its own after the fault: it writes to
the standard-error handle with `WriteFile`, not through the C runtime's
descriptor, names each frame by its module and offset rather than
through DbgHelp, and walks the loops and procs without the heap buffer
`xtc_inspect` uses, leaving out (and saying so) a loop whose lock stays
held, and showing a proc whose mailbox lock does without its mailbox
counters (`mbox=?`).  It formats with the C runtime's `snprintf`, which may
take the locale lock, and allocate a thread's runtime data the first
time that thread uses it, if the process changed its locale with
`setlocale`.  Naming a frame's module may take the loader's lock, so a
crash inside the loader may hang the dump: a second crashing thread's
wait ends the process, and with none it hangs until something kills
it.  Several threads crashing at once follow report 37's rule: the first
writes the dump, and the others wait up to 10 seconds for it.  Threads
that call `abort()` at the same instant are the exception: the C
runtime resets `SIGABRT` to its default before it calls the handler,
and an `abort()` that finds the default ends the process at once, so
the dump may stop short, even before its banner, and the exit status
may be the runtime's default for `SIGABRT`, exit code 3, rather than
`0xC0000409` (2 of 20 runs of four threads aborting together on a
loaded host).  No handler closes that window, which the C runtime opens
by resetting the action before it calls the handler.

A stack overflow leaves a thread no stack for a handler unless it
reserved some with `SetThreadStackGuarantee`.  libxtc's own threads (the
`xtc_par` and `xtc_blocking` pools, `xtc_thread_spawn`'s threads, and
the library's background threads) now reserve 32 KiB and get the dump.
A fiber's stack does not: each reservation is committed memory, about
25 KiB more per fiber measured over 4000 fibers, which a process with
hundreds of thousands of procs cannot spend.  So an overflow on a proc's
stack, on a loop thread, or on an application thread still ends the
process with no dump and with `0xC0000005`, as it did before; xtc_dump(3)
says so.

`test/msvc/test_crash_dump.c`, in the MSVC gate, runs itself as a child
for each case and checks the child's exit status and standard error: a
fault on a plain thread with the handler installed before and after the
guard, `abort()`, a divide by zero, a stack overflow on an
`xtc_thread_spawn` thread, a fault beside a loop with a parked and a
running proc (both listed), a proc fault the guard contains (no dump),
and four threads faulting at once (one whole dump, ten runs).  On the
unfixed library every case but the contained one fails.

## FIXED (main): an unpinned `xtc_par` pool lost about 4% on a shared core

davros report 43.  Since 2.7 the contended window has been a lease per
THREAD: a poller's own two gaps open its own lease, and only it polls
`spin_contended_ns`.  That rule was measured on pinned pools, where the
thread beside another process is always the same one.  In an unpinned
pool (no `cpus`) the scheduler keeps moving the threads, so the one that
lands on the busy core is often not one whose lease is open, and it
polls the full `spin_ns` against the other process until two gaps of
its own arm it.  davros's decode (8 unpinned threads on 8 CPUs, a busy
loop on one of them, a 1 s lease) ran about 4.4% slower on 2.7 and later
than on 2.6, whose window marked the whole pool.  A bisect with the
window really off on both sides put all of it in the commit that made
the lease per thread (7eb08b80), and 2.8 rebuilt with one arming opening
every lease came back to within 0.6% of 2.6.

`xtc_par_opts_t` gains `contended_pool`.  At 1, an unpinned pool (`cpus`
NULL, or no entry at or above 0) opens EVERY thread's lease when any
thread arms, so the thread the scheduler moves onto the busy core next
polls short at once; the trigger is still two gaps of one thread, and
each thread still renews its own lease by its own run delay.  A pinned
pool ignores it and keeps the per-thread lease, for the reason the 2.7
entry gives, so one opts struct can serve both kinds of pool.  0, the
default, is the per-thread lease unchanged, and so is any opts struct
built before the field (80 bytes; it is an `int64_t` at offset 80).
Other values are `XTC_E_INVAL`.  `test_sim_par` checks three pools: an
unpinned default and a pinned one that asked keep the lease per thread
(planted bug 232, every pool pool-wide, fails both), and an unpinned one
that asked opens every lease (288 `PAR_UNPINNED_ONE` fails it) while a
renewal extends only the renewing thread's.

It is opt-in because its cost is 2.6's.  Measured on a 48-core
bare-metal x86-64 host, turbo off:

- davros's decode in that shape, 20 rounds paired against 2.6 in each
  round (2.6 against itself: -0.14%), at the 1 s lease: per thread
  -4.60%, pool-wide -1.05%, about 1% below 2.6 and +3.80% over per
  thread (95% interval of the paired median +3.24 to +4.00), every round
  above it.  Quiet (no busy loop) it changes nothing (-0.01%).  At the
  50 ms default lease the same decode gained 0.4% (-0.6 to +1.2, 10
  rounds): the gain needs a long lease.
- `bench_par_contended`, an unpinned pool at 20 us per dispatch, 50 runs
  per arm, on a host busy with 40 bursty threads on CPUs that include
  the pool's own (harsher than the 2.7 table's busy condition: the
  window-off pool armed in 45 of 50 runs, not 6): at a 1 s lease,
  pool-wide lost a median 19.9% against the window off (39 of 50 runs
  below its band, the worst -20.6%), where per thread lost 10.1% (37 of
  50, the worst -10.8%) and 2.6 21.5%.  At the 50 ms default, pool-wide
  lost 2.7% (17 of 50, the worst -15.4%), where per thread lost 0.3% (2
  of 50, the worst -0.7%).

So set `contended_pool` for an unpinned pool that shares a core with one
steady competitor and uses a long `contended_ns`, as davros's decode
does; leave it 0 on a host busy with bursty load, and at the default
lease, where it buys nothing measured.  xtc_par(3) has the tables.

## FIXED (main): an `xtc_xproc` child's crash reached its parent only after its core

The kernel keeps a dying process's descriptors open until its core is
written, so an `xtc_xproc` child that crashed with cores enabled gave
its parent no sign for as long as that took: no message, no end of the
channel, and the DOWN only once the child was reaped.  Found by davros
(report 63): a 360 MB engine process took 66 to 126 s to dump, and all
that time the server kept sending requests into it.

`xtc_crash_handler_install`'s handler now shuts the write side of an
`xtc_xproc` child's channel to its parent before it writes the dump, so
the parent's relay sees the end of the channel at once.  A parent asks
to be told with `xtc_xproc_notify_end` (or `xtc_xproc_sup_t.notify_end`
for a supervised child; the struct grows from 80 to 88 bytes, and zero
is the old behaviour): its receiver gets one `XTC_MSG_SYS` end notice,
which `xtc_xproc_end_info` decodes, after the child's last message and
before its DOWN.  The DOWN keeps its contract: it still comes when the
child is reaped, with the real signal.  A child without the handler
sends the notice with the DOWN.  On Windows, the unhandled-exception
filter and the `SIGABRT` handler that davros report 64 added shut the
send side of the child's loopback socket first, so the notice works
there too, and the DOWN of a Windows child that calls `abort()` now
carries reason 6 (it was 9, the low byte of `0xC0000409`).  It is an
exit code: a Windows crash DOWN has kind `XTC_DOWN_KIND_EXIT`, with the
NTSTATUS mapped to a signal number as its `exit_code`, where a POSIX one
has kind `XTC_DOWN_KIND_SIGNAL`.  `xtc_panic` (`XTC_PANIC`,
`XTC_ASSERT`) ends the channel the same way before its dump, with or
without the handler.
`test_xproc`
(`/m10.10/xproc/crash_end_stalled`) holds a child in its crash handler
and checks that the notice arrives while the child is alive and the
DOWN only once it is killed; `/m10.10/xproc/crash_end_core`, with
`XTC_TEST_XPROC_CORE_MB` set, measures a real core write (2 GiB: the
notice 3.1 s before the DOWN with cores on, 0.23 s with them off).
`/m10.10/xproc/crash_end_fork` checks that a crash in a process an
xproc child forks does not end the child's channel, and on Windows
`/m10.10/xproc/crash_end` holds an aborting and a faulting child in the
handler and checks the notice comes while each is alive.

## FIXED (main): a supervised child process's `recv_to` could not learn its pid in time

`recv_to` of an `xtc_xproc_child_body` child learned each incarnation's
pid only from that incarnation's first message.  Before it, nothing
`recv_to` could read named the pid: the body kept it to itself, the
spec's registered name names the body, and a monitor of the body is not
ordered with the messages.  Found by davros (report 59), whose router
must send a new child the jobs it holds, monitor it while it loads, and
reject a message from a pid that is neither the current child nor a
dead one.

`xtc_xproc_sup_t` gains `notify_up`.  When it is nonzero, `recv_to`
receives an `XTC_MSG_SYS` message at the start of each incarnation,
which `xtc_xproc_up_info` decodes to the pid that incarnation's messages
and DOWN will come from.  It arrives before the first of them and after
every message and the DOWN of the incarnation before.  A body that is
killed rather than ending on its child's DOWN now waits, for up to 4 s
from the kill (the longest `xtc_xproc_destroy` takes), until its dying
child's last message has reached `recv_to`, so the next start cannot
overtake it.  The struct grows from 72 to 80 bytes, and
zero is the old behaviour.  `test_xproc` checks the order start,
messages, DOWN for three crashing incarnations
(`/m10.10/xproc/supervised_backoff`) and for a killed body whose
`recv_to` is full (`/m10.10/xproc/supervised_kill_order`).

## FIXED (main): a supervised child process's `recv_to` never learned that it died

An `xtc_xproc_child_body` child sends its messages to the spec's
`recv_to`, but the body itself armed the monitor whose DOWN is ordered
after them, and discarded the pid they come from.  So `recv_to` could
not tell when it had a dead incarnation's last message, nor which
incarnation sent one; a monitor of the body does not help, since its
DOWN comes from another sender.  Found by davros (report 56), whose
router must answer a dead engine's streamed requests only once it has
every piece.

`xtc_xproc_sup_t` gains `notify_down`.  When it is nonzero, `recv_to`
also receives each incarnation's DOWN, from the pid that incarnation's
messages come from and after the last of them, which is the ordering
`xtc_xproc_recv_from` gives its own caller; the next incarnation's
messages come from a new pid.  The struct grows from 64 to 72 bytes,
and zero is the old behaviour.  `test_xproc`
(`/m10.10/xproc/supervised_backoff`) checks three incarnations, each
three messages and then one DOWN from the same pid.

## FIXED (main): an `xtc_xproc` child's reply could wait 20 ms in the parent

The parent relays a child's `xtc_xproc_parent_send` frames to the
receiver named by `xtc_xproc_recv_from`.  The relay alternated a 20 ms
wait for a frame with a 20 ms wait for the child's exit that did not
watch the channel, so a frame sent during the second sat in the socket
until it ran out: a reply due 20 to 40 ms after the previous one
arrived at 40 ms.  Found by davros (report 44): an isolated engine's
decode steps took about 20 or about 40 ms and nothing between.

The relay now waits only on the channel and checks the exit after each
read, so a frame is delivered as it arrives at any delay.  An exit is
still seen at once, from the end of the channel the dead child leaves,
or within 20 ms if a descendant that inherited the channel holds it
open, as before.  `test_xproc` (`/m10.10/xproc/reply_latency`) times a
reply due at 25 ms.

Once the channel has ended, the relay waits for the exit in
`xtc_osproc_wait`, and an error there ends the relay with a DOWN of
kind `XTC_DOWN_KIND_NOCONNECTION`, which a supervised child's body
treats as the child's death.  The relay used to retry such an error
without end.  `xtc_osproc_wait` itself polls when it cannot register
the child's pidfd (`XTC_E_RESOURCE`, as for a pidfd past `FD_SETSIZE`
on the select backend), so that is not one of them.  What is left is
an allocation that fails in the wait, and a `waitpid` that fails, as it
does when the program ignores `SIGCHLD` or something else reaps the
child, when no status exists to report.  `test_osproc` (`/m10/osproc/wait_high_pidfd`) waits on a
pidfd past 1024.

## FIXED (main): an `xtc_xproc` send from a fiber failed on a full channel

`xtc_xproc_parent_send` promises that a fiber sender parks when the
channel is full.  It returned `XTC_E_INTERNAL` instead and the message
was not sent, after about 220 kB the receiver had not read (the default
AF_UNIX socket buffer on Linux).  The child's pump waits on the channel
for reading, on the same loop as the sender, and every io backend keys
a registration by descriptor number, so the sender's wait for
writability on the same descriptor was refused.  The parent's
`xtc_xproc_send` failed the same way when it met a full socket while
the relay was waiting on the channel.  Found by davros (report 57): a
300 kB request ended the sender proc, and with it the engine process.

Each side's senders now write through a close-on-exec `dup(2)` of the
channel, the same socket under its own number, so the two waits never
share a registration.  `test_xproc` (`/m10.10/xproc/send_full_socket`)
sends 1 MiB from the child to an idle receiver and three 512 KiB
frames from the parent just after its relay starts.  Two procs that
wait on one descriptor on one loop are still refused, as
`xtc_proc_wait_fd` documents ("one fd, one waiter"); a program with a
reader and a writer on one socket gives the writer a `dup(2)` too.

## FIXED (main): an `xtc_svr` cast or info callback could not see the message's sender

`handle_cast` and `handle_info` are passed the message's bytes and
nothing else, so a server that had to know who sent a cast trusted a
pid the sender wrote into the payload, which any proc can forge.  The
library records the sender in every envelope (the `from` that
`xtc_recv_match_info` reports) but never handed it to a server.  Found
by davros (report 39): its disk store takes a write completion only
from the writer proc it monitors, and in davros's review, with its
payload guard removed, a stray completion from another proc freed a
record the writer was still using.

`xtc_svr_callbacks_t` has two more callbacks, `handle_cast_info` and
`handle_info_info`, which are also passed the envelope as an
`xtc_msg_info_t`.  A server that sets one is given it instead of the
plain callback of the same kind, and a server built with the smaller
struct gets the plain callbacks as before.  xtc_svr(3) and `xtc_svr.h`
say what `from` is for each kind of message a server receives.  The
struct grew from 56 to 72 bytes on a 64-bit target, at its end.
`test_svr` (`/m10.5/svr/callbacks_see_sender`) casts from two procs and
a registered thread and checks each sender, and checks a DOWN's.

## FIXED (main): the memory-pressure listener reported pressure when nothing stalled

`xtc_slab_pressure_create`'s listener, in a process without
`CAP_SYS_RESOURCE`, could call its callback (after reaping every slab
cache) one or two times in its first seconds on a host that was not
stalling at all.  It needed only a host whose memory stall since boot
had passed the trigger's 150 ms, which a long-running host has.  The
kernel seeds a new unprivileged trigger's window from one stall total
and then updates it from another, and the two differ by most of the
stall since boot; every kernel from 6.4 on does this.  Found by davros
(report 38), which dropped its prompt snapshots at every start.

The listener now reads the file's `some` total when it is created and
at each event (a trigger descriptor reads the file back from offset
0), and passes an event on only when the total grew by 150 ms since the
reading before.  The kernel's events are at least 2 s apart; the
readings, taken when the listener's thread wakes, can be a little
closer.  Stall already counted at the previous event is not counted
again, so a second burst within about 2 s of a reported one is passed
on only if its own new stall reaches 150 ms; a sustained stall at the
trigger's rate and the first burst after create are always passed on.
It does not read the file on a timer: a read runs the kernel's
averaging step without its trigger step, and reads once a second kept a
real 0.4 s stall from raising any event.  `test_slab`
(`/m11/slab/pressure_event_needs_stall`) drives the check with recorded
totals.  On a host up 8 days with 82 s of stall since boot, the
report's probe saw an event with no stall in 4 of 20 runs before and in
none of 20 after, and a real stall under a 32 MiB `memory.high` is
still reported.

## FIXED (main): gcc warned at -O3 in libxtc's own build

Built with gcc 12 or later at `-O3` (with or without `-march=native`),
libxtc drew eight to ten warnings that `-O2` does not:
`-Wstringop-truncation` on the `strncpy` copies of a metric's name in
`src/ptc/stats.c`, and `-Wstringop-overflow` on the kill check in
`__do_recv` (gcc followed a path where the proc was NULL after a
resume, which cannot happen: a proc resumes on its own coroutine).
Neither was a defect, but a packager building with `-Werror` could not
build at all.  Found by davros (report 52).  The names are copied with
a bounded copy that always terminates, as the Unix socket paths in
`src/io/io_net.c` now are too, and `__do_recv` aborts if the invariant
ever fails.  The gcc and clang CI jobs now also build the library at
`-O3 -Werror`.

## ADDED (main): `xtc_batch_get_free_units` answers from any thread

davros report 47, item 1.  A planner on a device thread packs the step
it is about to launch while the previous one runs, and needs to know
whether a growth fits as it packs.  `xtc_batch_post_change` returns
before the change is applied, and `xtc_batch_get_stats` may be called
only from the group's loop, so the planner kept its own count and the
group's was a mirror.  `xtc_batch_get_free_units(group, &out)` writes
`resource_capacity` less the group's reservation, and may be called
from any thread: the reservation has one writer, the group's loop,
which now stores it atomically.  The answer is a snapshot, so a growth
it says fits can still be refused (`charge_refused` reports that); it
is the group's view, not a lease.  The same report's item 2, a
reference-counted shared charge, is not added: xtc_batch(3) SHARED UNITS
now says the group does not count shared units, and how to charge them.
Item 3, what `@stability experimental` means for this header, is now
said in the header and in xtc_batch(3) DESCRIPTION, from the tier's
definition in `docs/abi-stability.md`: any minor release may change or
remove it, and says so in its notes.

## FIXED (main): `xtc_batch_loop_for_device` answered loop 0 before a placed executor ran

davros report 47, item 4.  Since 2.9 an executor created with a
placement (`xtc_exec_opts_t.cpus` or `XTC_EXEC_PLACE_CORES`) knows each
loop's NUMA node from its plan before it runs, and xtc_batch(3)
PLACEMENT said the helper then answers before the run, when a group is
created ahead of it.  It did not: the helper also skipped every loop
that had not yet been stepped, a test from before the node table
started at -1 for an unknown node, so before the run it always
answered loop 0.  The test is gone; a loop whose node is -1 still never
matches, so an unplaced executor answers loop 0 before its run as
before.  The report's question, whether a group created at run time
gets the loop nearest its device: yes, and it already did, since a
started loop's carrier records its node before the loop runs any code.
`test_batch` checks both on a host of two nodes that a test-only seam
describes (this one may have a single node and no device).

## FIXED (main): a virtual `xtc_par` pool kept its workers' state across simulator runs

davros report 51.  A pool made while the simulator is active, or in a
sim build, has no threads: its virtual workers step the pool's own
machines on the calling thread, and keep them between dispatches so a
worker can wake late or straddle two dispatches.  They also kept them
from one activation to the next.  A pool made once per process and used
by several seeds started each run with the last run's parked, late and
half-finished workers, so a seed dispatched in a different order
depending on the seeds run before it in the process, and replayed
differently (davros saw seed 0xb48152b0967f2953 dispatch 0,2,1,3 on its
first run and 0,1,3,2 on its replay).  Measured on main, 110 of 200
seeds dispatched four items differently on a pool that had first run
another seed.

The first dispatch, or the destroy, of a virtual pool under a new
activation now puts its workers back as `xtc_par_create` left them, so
a kept pool replays each seed as a new one would (0 of 200).  The
counters carry on.  Resetting was chosen over refusing such a pool,
which would have made every harness that keeps one pool for the process
make it again per seed.  A pool made with threads is still refused
(`XTC_E_STATE`) while the simulator is active, and runs nothing; that
already held.  `test_sim_par` runs each seed on a pool that first ran
another seed, against a new pool, and the first seed again in a fresh
process; planted bug 285 keeps the old state and fails it at the first
seed.  `test_par` (`/m9/par/sim_refused`) checks the refusal.

## FIXED (main): on Windows a child whose root ended at once was reported as exit 96

The Windows `xtc_xproc_child_main` spawned the child's root proc and
only then had another proc monitor it, so a root that ended before that
proc first ran was already gone when `xtc_monitor` was called.  The
monitor then got a synthesized `XTC_DOWN_NOPROC` DOWN, and the child
exited with that reason truncated to 8 bits, 96, whatever the root's
own code.  POSIX fixed the same race in 1.50 with
`xtc_proc_spawn_monitor`; the Windows child now spawns its root the
same way, so the monitor exists before the root can run.
`test_xproc` (`/m10.10/xproc/exit_at_once`) spawns children whose roots
end at once with codes 0, 1, and 11 and expects each code in the
parent's DOWN; on the unfixed library all three arrived as 96.

## FIXED (main): on Windows `xtc_xproc_destroy` freed the handle a monitor's shadow still read

`xtc_xproc.h` says `xtc_xproc_destroy` is safe while the child is
monitored, and on POSIX the shadow proc that reports the DOWN holds its
own reference to what it reads.  The Windows destroy had no such hold:
it unregistered the exit wait, closed the process handle and the
socket, and freed the handle while the shadow, parked between its polls
of the channel, still pointed at it.  The shadow then read freed memory
when it woke, and with the exit wait gone nothing set the exit latch it
waits for, so the monitor got a wrong DOWN or none.  The shadow and the
handle now share a reference-counted owner of the process handle, the
socket, and the exit latch, freed by whichever lets go last; destroy
waits up to 2 s for the terminated child and latches its exit code
itself, so a parked shadow reports the child's end and then frees the
owner.  `test_xproc` (`/m10.10/xproc/destroy_monitored`) destroys a
monitored live child while the shadow is parked, with a free hook that
poisons each freed block, and expects a DOWN with the terminated
child's code; it also lets a child exit before the destroy.  On the
unfixed library the DOWN came as `XTC_DOWN_KIND_NOCONNECTION`, the
shadow having read the poisoned latch.

## FIXED (main): `xtc_osproc_spawn` could not start a console child without a console window on Windows

A console program started by a parent with no console of its own (a
service, a detached process, a GUI program) gets a new console, and in
an interactive session its window shows on the desktop while the child
runs.  `CreateProcess` avoids that with `CREATE_NO_WINDOW`, which
`xtc_osproc_spawn` had no way to pass.  Found by davros (report 49):
its update check runs curl.exe and could not move onto
`xtc_osproc_spawn` without a window per check.  `xtc_osproc_opts_t`
has a new field, `no_window`; non-zero adds `CREATE_NO_WINDOW` on
Windows and is ignored on POSIX.  The default is unchanged, because a
child that opens `CONOUT$` itself would write to a hidden console.
`test_osproc` (`/m10/osproc/win_no_window`) checks that a child spawned
with the field has no console window and one spawned without it has
one.

## FIXED (main): on Windows a parent got a live child's `xtc_xproc_parent_send` only when the child exited

A parent that called `xtc_xproc_recv_from` received the child's
messages only once the child exited, and the parent's loop ran nothing
else in the meantime.  The parent's end of the control socket was left
blocking, so the relay's read stalled the loop thread until the child
wrote or exited; and the Windows frame readers and senders tested
`errno` for a would-block, which Winsock leaves alone (it reports
`WSAEWOULDBLOCK` through `WSAGetLastError()`), so on a non-blocking
socket the first empty read ended the relay.  Found by davros (report
50): an isolated engine's first message, and so the server's start,
waited for the child's exit.  The parent's end is now non-blocking,
the readers and senders test Winsock's own code, and the relay polls
the socket and sleeps its proc between polls, so other procs run.
The sleep asks for 1 ms but lasts one Windows timer tick, about
15.6 ms unless some process has raised the timer resolution, so a
message now arrives within about a tick of the send; an idle relay
measured 1.4 to 2.9 ms of CPU a second over a 10 s child.

The same errno tests were in the public `xtc_net_recv_frame` and
`xtc_net_send_frame`, so on Windows both failed with `XTC_E_INTERNAL`
at the first would-block on any socket, and every `xtc_net` socket is
non-blocking: a frame that did not arrive or leave in one call failed
on a listened, accepted, or dialled socket alike.  Off a fiber their
wait failed at once.  Both now wait, parking a fiber and in `WSAPoll`
off one.  The parent's `xtc_xproc_send` into a full channel used to
block the loop thread; it now parks the sending proc.  The errno tests
in `xtc_net_recv_frame`, which is shared code, go through the same
helpers on POSIX, which make the tests they always made.

`test_xproc` (`/m10.10/xproc/parent_send_live`) checks that the
message arrives while the child lives and that another proc on the
loop keeps running; `/m10.10/xproc/to_child_full` sends 6000 messages
of 1 KiB to a child whose root reads only after 1.5 s, past its
mailbox cap and the socket buffers, and checks that every message
arrives and that another proc ran during the sends.

## FIXED (main): on Windows the default `reuseaddr` let a second listener bind a port in use

`XTC_TCP_OPTS_INIT` sets `reuseaddr`, which set `SO_REUSEADDR` on
every platform.  On POSIX that lets a listener bind a port held only by
connections in TIME_WAIT and still refuses one another socket listens
on.  Windows `SO_REUSEADDR` lets a second socket bind a port in use,
and which listener got a connection was undefined: two servers started
on one port both came up.  Found by davros (report 46).  On Windows
`reuseaddr` now sets `SO_EXCLUSIVEADDRUSE`, so the second listen fails
as it does on POSIX, and a socket asking for `SO_REUSEADDR` itself
cannot take the port either.  A restart that finds only idle
connections in TIME_WAIT on the port rebinds, with the option or
without it, as measured on loopback, and so did one after the old
server's accepted end closed with 2 MiB unread by a peer that never
read.  Microsoft documents one case that differs from POSIX
`SO_REUSEADDR`: after an `SO_EXCLUSIVEADDRUSE` listener that accepted a
connection closes, another exclusive socket cannot bind the port until
that connection is inactive, and a connection with unacknowledged data
or a peer that never closes may stay active indefinitely; a server
that shuts its connections down gracefully (shutdown, then read to the
end) avoids it.  `XTC_TCP_APPLIED_REUSEADDR` reports
`SO_EXCLUSIVEADDRUSE` on Windows, on a dialled or accepted socket as
well as a listener (measured: Windows takes the option on each).
`test_net` (`/m2/net/tcp_port_in_use`) runs on every platform.

## FIXED (main): `xtc_aio_preadn` and `xtc_aio_submitn` parked for good on reads that finished at submit

The native batch paths counted every accepted submit as in flight and
parked until a completion woke them.  IOCP finishes a `ReadFile` that
returns at once (any read on a handle opened without
`FILE_FLAG_OVERLAPPED`, and a read the file cache satisfies) inline
and posts nothing to the port, so a batch of such reads parked with
nothing left to wake it: on Windows `xtc_aio_preadn` of a file just
written never returned.  The simulator's I/O backend with faults off
also completes inline, and there both calls ended the run with
`XTC_E_DEADLK`.  Found by davros (report 45): every expert read of
`--expert-stream` hung its fiber.  Both calls now count what is still
in flight before they park, as the scalar calls always did.
`test_aio` (`/aio/preadn_inline`) reads a just-written file in one
batch, with a watchdog on the loop, and runs in the MSVC set.

## FIXED (main): clang-cl warned about five unused statics on Windows

A clang-cl build of the library at `/W3` printed five
`-Wunused-function` and `-Wunused-variable` warnings, for definitions
whose only users sit under a POSIX guard: `child_pump_proc` in
xproc.c, `topo_scale_capacity` in os_topo.c, `g_handler_installed` in
preempt.c, and `__slab_tls_once` and `__slab_tls_key_init` in slab.c.
cl.exe does not warn about unused statics, so the MSVC build was
already clean.  Found by davros (report 48), whose Windows build
counts warnings.  Each definition now sits under its users' guard;
nothing else changed.

## FIXED (main): a dial9 dump lost a thread's or proc's name once the tail ring wrapped

A proc's `xtc_proc_opts_t.name` and a thread's `xtc_thread_register`
name reached the tail only on its SPAWN record, and the ring holds the
last 16384 records.  Once later records overwrote the SPAWN, every
record of that proc or thread in `xtc_tail_dump_dial9` (and so in
`xtc_tail_spill_dial9`) showed a pid with no name, and the viewer could
not tell which thread it was.  Found by davros (report 55): a server's
device thread lost its name after one long stream, and its engine and
listener procs lost theirs in any long run.

The library now keeps the name of each running registered thread (up
to 512 at a time, dropped at the thread's exit), and a dial9 dump
writes a `TaskSpawnEvent` at the trace's first timestamp for every live
named proc and registered thread whose SPAWN the ring no longer holds.
The dump still allocates nothing beyond its snapshot.  A label is not
kept, and the XTCL dump (`xtc_tail_dump`, read by `tools/xtc-tail.py`)
and `xtc_tail_read` are unchanged: they carry the ring's records,
which have no strings.  `test_tail_dial9` wraps the ring under a live
named proc and a registered thread and checks that both are named.

## FIXED (main, 2.9.1, 2.1.16): an `xtc_lrlock` without a `sync_fn` lost or doubled updates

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

## FIXED (main, 2.9.1): sqlxtc could lose commits on a restart right after a kill -9

A process killed with an io_uring write in flight is reaped before the
write reaches the file: the kernel completes the request after the
exit, tens of milliseconds later on a slow disk.  The sqlxtc example's
open could run in that window, read the WAL, truncate its torn tail and
append there, and the dead process's last frame then landed on top of
the new one: a commit the restarted server had acknowledged was lost,
and one it had dropped came back.  The CI failure of
`test_crash_oracle` on seed 6 was this; on a store over a disk with a
25 ms write latency it failed nearly every run, on 2.9 and on main.
Every fd that writes a store file now holds a shared `flock`, which the
in-flight request keeps alive past the exit, and the open takes an
exclusive one on the page file and each WAL segment before it reads
them, waiting up to 60 s (and refusing the open with every file
untouched if a writer is still there).  The oracle passed 9 of 9 runs on
the slow disk after.  `test_close_kill` checks that the open waits.
The library is not affected: this is the example's storage engine.

## FIXED (main, 2.1.15): a timed wait on Windows could time out early

On Windows a timed off-loop wait (`xtc_amutex`, `xtc_arwlock`,
`xtc_notify`, `xtc_sem`, `xtc_wg` and the other `sync.c` waits with a
`timeout_ns`, and the futex stand-in under them) could return its
timeout code before its timeout had passed: the condition-variable
sleep it rests on is timed on the scheduler tick, and returned early (a
2 ms wait ended after 1.39 ms).  The wait now checks the clock after a
timeout and sleeps again for what is left, so it returns its timeout
code only once the deadline has passed.  Other platforms are not
affected.

## FIXED (main, 2.1.15): sqlxtc did not stop on SIGTERM under a scan load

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

## FIXED (main, 2.1.14): a signal restarted an `xtc_io_poll` wait with its whole timeout

The epoll, poll, kqueue, event-port and AIX backends retried an
interrupted wait with the caller's whole timeout, so a thread signalled
more often than its timeout never timed out.  On macOS the preemption
tick (`xtc_exec_set_preempt`) is wall-clock time and signals every
armed loop thread, idle or not, so a loop parked on a timer longer than
the tick interval slept until a tick happened to miss it.  A signal now
ends the wait (`XTC_OK`, no events) and the loop polls again with what
is left of its deadline, as select and io_uring already did;
`test_io_events` (`/m2/io_events/E9_signal_ends_wait`) covers it.

## FIXED (main, 2.1.14): the kqueue backend reported a readable fd only once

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

## DEPRECATED (2.9): fourteen `_d`, `_mt`, and `_ex` names get names from the verb list

The API conventions close the verb vocabulary (rule N5) and allow no
`_d`, `_mt`, `_ex`, or `_opts` suffix for a variant.  Twenty-two
shipped functions had one, and 2.2 had already deprecated two of them.
2.9 gives fourteen more names that say what they do and deprecates the
old ones, so 3.0 only deletes:

- the six rcu domain calls, `xtc_rcu_<verb>_d`, are
  `xtc_rcu_domain_<verb>`, the handle's name first (rule N1);
- the six cross-loop batch calls, `xtc_batch_<verb>_mt`, are
  `xtc_batch_post` and `xtc_batch_post_<verb>`: they post a record
  that the owner loop applies at its next drain;
- `xtc_down_decode_ex` is `xtc_down_info`, the verb that fills one
  entity's struct;
- `xtc_runtime_tuning_check_ex` is `xtc_runtime_tuning_visit`, which
  returns `XTC_OK` and stores the finding count through a third
  argument (rule E1) where the old name returned it.

Each old name still works through 2.x, as a deprecated bridge that
calls the new one (docs/deprecations.md has the table), and 3.0 removes
it (CHANGED (3.0) below).  The new names are in the `XTC_2.9` node;
abidiff against v2026.12.12 reports functions added and none removed.

The other outliers have no name in 2.x that the rules allow, because
the name each should have is the base call's, which a different
signature holds until a major release.  `xtc_notify_create_opts`,
`xtc_barrier_create_opts`, `xtc_recv_match_ex`,
`xtc_net_apply_tcp_opts_ex`, `xtc_lrlock_create_ex`, and
`xtc_alrlock_create_ex` stay, undeprecated, and fold into their base
call in 3.0 (CHANGED (3.0) below).
`xtc_amutex_create_ex` and `xtc_slab_pressure_listen_ex` were already
deprecated in 2.2.

## DEPRECATED (2.9): the xtc_aio calls that return a count or a descriptor in the int

A function that can fail returns `XTC_OK` or a negative `XTC_E_*`, and
a count or a descriptor comes back through an out-parameter (rule E1).
Five `xtc_aio` calls returned theirs in the int, beside
`XTC_E_SYS(errno)`, so a byte count of 0 and an error shared one value
space, and the scalar pair took a `uint32_t` length against rule A3.
2.9 adds the forms 3.0 keeps and deprecates the five:

- `xtc_aio_pread`, `xtc_aio_pwrite`, `xtc_aio_preadv` and
  `xtc_aio_pwritev` are `xtc_aio_read`, `xtc_aio_write`,
  `xtc_aio_readv` and `xtc_aio_writev`, which take a `size_t` length
  and store the bytes moved through a fifth argument.  A short transfer
  is `XTC_OK` with fewer bytes, as `pread(2)` makes it, and one call
  moves at most `XTC_AIO_MAX_LEN` (0x7ffff000) bytes.
- `xtc_aio_open` is `xtc_aio_open_fd(path, flags, &fd)`, the signature
  of `xtc_fs_open`.

Every other result is the old name's (`XTC_E_SYS(errno)`), and a NULL
out-parameter is `XTC_E_SYS(EINVAL)`, the code the family gives a NULL
argument, so a caller's error handling does not change when it moves.
Each old name still works through 2.x, as a deprecated bridge one call
away from the new one (docs/deprecations.md has the table), and 3.0
removes it; abidiff against v2026.12.12 reports functions added and
none removed.

The rest of `xtc_aio` already fits the rule (`fsync`, `fdatasync`,
`fallocate`, `sync_range`, `stat`, `rename`, `unlink`, `sync_dir` and
`dir_read` return 0 or an error; `preadn` and `submitn` return
`XTC_OK` with a result per request), and so does all of `xtc_net` and
`xtc_tls`: their descriptor calls take `int *out_fd`, their sends
succeed only whole, and their reads take a `size_t *` count.
`xtc_aio_req_t.len` stays `uint32_t` in 2.x: it is a field of a
shipped layout.  3.0 makes it a `size_t` (CHANGED (3.0) below).

## CHANGED (3.0): xtc_sim, xtc_inject, xtc_thread and xtc_par are stable

The four headers move from the experimental tier to the stable one, and
`<xtc.h>` includes them.  The simulator's application API, the
injection points, the placement and plain-thread calls, and the compute
pool all have users (the DST tiers and the examples' DST programs, the
placement examples, the pools of outside programs), and their shape had
settled, so they now carry the promise the rest of the stable tier
does: no incompatible change within the 3 line.

Each declaration was checked against the naming and outcome rules
first; 24 names and six calls' codes or types changed with it, with no
2.x deprecation (the headers were experimental): the scheduling policies are
`XTC_THREAD_SCHED_*`, `xtc_topo_cpu_t` is `xtc_topology_cpu_t`,
`xtc_par_stats` is `xtc_par_stat` (filling an `xtc_par_stat_t`),
`xtc_inject_check` is
`xtc_inject_has_attachment`, `xtc_sim_active` is `xtc_sim_is_active`,
and the rest are in [Upgrading to 3.0]({{ '/reference/upgrading-3.0/' |
relative_url }}) under "Promoted headers".  `scripts/migrate-3.0.sed`
rewrites the renames; `scripts/migrate-3.0.txt` lists the calls that
keep their names and change a code or a type (`xtc_inject_detach` and
`_wakeup` return `XTC_E_NOTFOUND` for an unknown name,
`xtc_sim_io_ns_crash` returns `XTC_E_RESOURCE` past its bounds,
`xtc_sim_exec_run` takes an `int64_t` step budget).
`test/dist/test_deprecated.sh` runs the sed script over a fixture of
2.x uses of every renamed name.  `xtc_par_fn` keeps its cookie-first
argument order, an exception to rule N3 the same page explains.

## CHANGED (3.0): the deprecated 2.x names are removed

Every name 2.x deprecated is gone from the 3.0 headers and from
libxtc.so.3: the 93 rows of docs/deprecations.md's table other than the
lock layer's four frozen aliases (79 functions, 4 type names, 6
initializer macros, and the 4 `XTC_PARK_*` enumerators).  That covers
the 2.2 renames, `xtc_exit_pid_deadline`, the 2.9 `_d`, `_mt`, and `_ex`
renames, `xtc_aio_open`, which returned a descriptor in the int, and
the `xtc_rwlock_*` bridges with the `xtc_rwlock_t` typedef.
`xtc_reg_register` stays, as the short form of a unique
`xtc_reg_put` (a taken name is `XTC_E_EXIST` under it, `XTC_E_INVAL` in
2.x).  The four
`xtc_aio` data calls that returned a count in the int,
`xtc_aio_pread`, `_pwrite`, `_preadv`, and `_pwritev`, keep their
names with the 2.9 out-parameter form (below).  The lock layer's four aliases went with its
own 3.0 change (below), and `src/xtc_deprecated.c` with them.

A program that still uses an old name fails to build against 3.0.
`scripts/migrate-3.0.sed` rewrites the renames that keep their
arguments, and `scripts/migrate-3.0.txt` lists the rest with how to
call the new name ([Upgrading to 3.0]({{ '/reference/upgrading-3.0/' |
relative_url }}), "Removed names").  The `xtc_rwlock` name is not
reused in 3.0, so a 2.x caller of the thread lock gets a build error
rather than a fiber lock; the thread lock's struct tag is now
`struct xtc_thrd_rwlock`.  `XTC_DEPRECATED` and
`XTC_NO_DEPRECATION_WARNINGS` stay for later 3.x deprecations.
`test_deprecated` checks that migrate-3.0.sed leaves exactly the names
migrate-3.0.txt lists, and that no installed header declares an old
name.

The p-names take the 2.9 out-parameter form, so
`xtc_aio_pread(fd, buf, len, off, &n)` returns `XTC_OK` with the count
in `n`, and the 2.9 names of that form (`xtc_aio_read`, `_write`,
`_readv`, and `_writev`) are gone: a call that takes an offset keeps
the `p`, as `pread(2)` and `xtc_fs_pread` do.  `scripts/migrate-3.0.sed`
renames a 2.9 caller; a 2.x caller of a p-name is a hand move.

With the count-returning forms gone, `xtc_aio_req_t.len` is a `size_t`,
the type the scalar calls take, so a batched request takes the length a
scalar call does.  The struct is 56 bytes (it was 48): `len` moved to
offset 16 and every later field by 8, so a 2.x binary must be rebuilt.
A request longer than `XTC_AIO_MAX_LEN` is a short transfer, as with
`xtc_aio_pread`, not a length truncated to 32 bits, and `xtc_aio_submitn`
refuses one that is linked (`XTC_E_INVAL`: it could never move all its
bytes, so its link would never be followed).  `test_aio_preadn`
(`/short_at_eof`) and `test_aio` (`/submitn`) cover them.

## CHANGED (3.0): the lock layer is unfrozen, five `_ex` and `_create_opts` names fold into their base, and `xtc_recv_match_ex` is renamed

Through 2.x the lock layer was frozen (its structs kept the 1.0 layout,
and a better name was added beside the old one), and six calls had an
`_ex` or `_create_opts` twin the conventions do not allow, because the
base name held a signature that could not take the extra argument.  In
3.0 five of them fold into their base call, and the sixth,
`xtc_recv_match_ex`, is renamed `xtc_recv_match_info`, since
`xtc_recv_match` keeps its 2.x arguments.
[Upgrading to 3.0]({{ '/reference/upgrading-3.0/' | relative_url }}),
"Lock layer" and "Folded names", has the before and after of each call.

- `xtc_lockmgr_opts_t`, `xtc_lockmgr_stat_t`, and `xtc_lrlock_opts_t`
  start with `size_t size` and follow the size-first contract.  Their
  initializers are `XTC_LOCKMGR_OPTS_INIT`, `XTC_LOCKMGR_STAT_INIT`
  (new), and `XTC_LRLOCK_OPTS_INIT` (new); a zeroed struct is
  `XTC_E_INVAL`.  The layouts changed (the lockmgr structs 8 bytes
  longer each on x86-64; `xtc_lrlock_opts_t` keeps its 56 bytes, since
  `data_size` left it for `xtc_lrlock_create`'s first argument).
  `test_abi_sized` covers the three.
- `XTC_LW_EXCLUSIVE`, `XTC_LW_SHARED`, `xtc_lwlock_acquire_cond`, and
  `XTC_LOCKMGR_OPTS_DEFAULT` are gone; their 2.x replacements are the
  only names.
- `xtc_notify_create` and `xtc_barrier_create` take their options
  (`xtc_notify_create_opts` and `xtc_barrier_create_opts` are gone),
  and a NULL opts is the defaults.  The barrier keeps its required
  count as the first argument, `xtc_barrier_create(parties, opts, &b)`,
  as `pthread_barrier_init` does, so `xtc_barrier_opts_t` lost its
  `parties` field.
- `xtc_recv_match` keeps its 2.x arguments and payload predicate.  The
  receive that takes a mark, shows its predicate an `xtc_msg_info_t`,
  and fills `out_info` is `xtc_recv_match_info` (the 2.x
  `xtc_recv_match_ex`, its predicate `xtc_match_info_fn` the 2.x
  `xtc_match_ex_fn`); `xtc_recv_match_since` is gone (a marked receive
  is `xtc_recv_match_info`).
- `xtc_net_apply_tcp_opts` takes `out_applied` as its last argument,
  NULL when the mask is not wanted; `xtc_net_apply_tcp_opts_ex` is
  gone.
- `xtc_lrlock_create` and `xtc_alrlock_create` take the required data
  size and then an optional `xtc_lrlock_opts_t`
  (`xtc_lrlock_create(data_size, opts, &lr)`, NULL for the defaults);
  the positional callbacks and the two `_ex` creates are gone, and the
  opts struct holds no `data_size`.

The removed names are in docs/deprecations.md's table, so
`scripts/migrate-3.0.sed` rewrites the plain renames.  A name 3.0 keeps
with a new signature is a `changed` row there, which
`scripts/migrate-3.0.txt` lists as a hand move (with the 3.0 call),
since the name itself does not change.  `src/xtc_deprecated.c` is gone:
3.0 carries no bridge.

## CHANGED (3.0): a timed wait returns `XTC_E_TIMEDOUT`, a wrong context `XTC_E_STATE`

[Upgrading to 3.0]({{ '/reference/upgrading-3.0/' | relative_url }})
has the full tables, generated from the headers, with what each call
returned in 2.x and the test that asserts its 3.0 code.

- The 38 timed calls that 3.0 keeps and that returned `XTC_E_AGAIN` in
  2.x when their `timeout_ns` or `deadline_ns` ran out (`xtc_recv` and
  the selective receives, `xtc_proc_wait_fd`, the sync primitives, the
  svr and fsm calls and joins, `xtc_launch`, the net, TLS and osproc
  waits, among them) return `XTC_E_TIMEDOUT`, as the channel calls
  already did.  `XTC_E_AGAIN` means only "would block now": an
  `XTC_NOWAIT` attempt that found nothing, a `try_` call, or a full
  mailbox.  A 2.x caller that tests a run-out with
  `xtc_err_is_timeout(rc)` needs no change; one that compares with
  `XTC_E_AGAIN` compares with `XTC_E_TIMEDOUT`.
- `xtc_arena_group_discard` waits on a negative timeout, as every other
  call does: with `XTC_FOREVER` it waits until each member is gone.  In
  2.x it checked each member once.  Pass `XTC_NOWAIT` for a single
  check; that means the same in both.
- The 37 calls that refused a wrong calling context with another code
  (`XTC_E_INVAL` from `xtc_recv`, `xtc_proc_sleep`, `xtc_link`,
  `xtc_monitor`, the `xtc_pdict` and recovery-registry calls,
  `xtc_future_await` off a fiber and the rest, `XTC_E_AGAIN` from
  `xtc_recv_correlate`) return `XTC_E_STATE`.  `XTC_E_INVAL` means a bad
  argument value only, and a call checks its context before its
  arguments.  A strict-context build (below) finds the off-context
  calls in a program, on 2.x and 3.x alike.

`test_v3_outcomes` asserts the code of the build it is compiled
against, so it checks the 2.x codes on 2.x and the 3.0 codes here; the
run-out cases that need a network, TLS, or a child process are in their
own tests (`test_net_dial_deadline`, `test_net_resolve`,
`test_tls_server`, `test_osproc`, `test_isolated`, `test_net_frame`,
`test_accel`, `test_sup`), with the same switch.  `test_wait_census`
fails when a call whose code changed has no such test, and, on 3.x,
when any timed call returns `XTC_E_AGAIN` at its deadline or checks
once for a negative timeout, or any call refuses a wrong context with
anything but `XTC_E_STATE`.

## ADDED (2.9): `xtc_mem_map` places memory on a NUMA node

Nothing in the library could choose where memory lives: a buffer pool
sharded per NUMA node (sqlxtc computed its domains) still came from
`xtc_aligned_alloc`, placed by first touch, and huge pages needed a
private `mmap` and `madvise`.  The experimental `xtc_mem.h` adds
`xtc_mem_map(len, node, flags, &p)` and `xtc_mem_unmap(p, len)`: a node
number or `XTC_MEM_NODE_LOCAL`, bound on Linux with the `mbind` system
call itself (no libnuma), on Windows with `VirtualAllocExNuma`, and
`XTC_E_NOSYS` for a node elsewhere; `XTC_MEM_HUGE` (`MAP_HUGETLB`, else
transparent huge pages by `MADV_HUGEPAGE`) and `XTC_MEM_POPULATE`.  The
binding is a preference (a full node lends pages) and NUMA balancing
does not move a bound range.  `xtc_slab_opts_t` gains `node` (offset
112) with the flags `XTC_SLAB_NODE` and `XTC_SLAB_HUGE`, so a slab's
chunks come from it too, and sqlxtc takes `--storage-numa` and
`--storage-huge` (off by default: on the one two-socket host measured,
no placement beat it on a read-only lookup load and `interleave` lost to
it at 32 loops).  The simulator maps plain
memory and ignores the node.  `test_mem`, `test_slab` (`/placed`),
`test_sim_slab`, `test_sim_bufmgr`, and planted bug 269 cover them.

## ADDED (2.9): a strict-context build reports calls made outside their `@context`

3.0 returns `XTC_E_STATE` for every call refused for its calling
context, where 2.x returns `XTC_E_INVAL` from the calls added before
2.3 (`xtc_recv`, `xtc_proc_sleep`, `xtc_link`, `xtc_pdict_get`, and
the rest of the table in [Upgrading to 3.0]({{ '/reference/upgrading-3.0/'
| relative_url }})).  A program that branches on `XTC_E_INVAL` for such
a call changes behaviour, and nothing in a 2.x run says where those
calls are.  A build configured with `--enable-strict-context` (meson:
`-Dstrict_context=true`; on in every `--enable-diagnostic` build) now
logs one `WARN` line through the default logger for each refusal,
naming the call, its tag, the code, and the caller's address, once per
call site.  It also logs a `FIBER` call (`xtc_notify_wait`,
`xtc_sem_acquire`, `xtc_amutex_lock`, the `xtc_arwlock` and
`xtc_lock_get` acquires, `xtc_gate_drain`, `xtc_future_wait`, and the
parking channel calls) that blocks a thread while that thread runs a
loop outside any fiber, in a step task or a callback, where the wait
stalls everything else on the loop.  The codes the calls return do not
change, a default build compiles the reports out, and with no default
logger nothing is written.  `test_strict_context` covers both builds.

## ADDED (2.9): xtc_chan parks a fiber

A channel's calls never waited.  A consumer could register a waker on
an mpsc, demand, or oneshot channel and come back when it fired, but a
producer facing a full mpsc or mpmc queue, a receiver of an empty mpmc
queue, and a broadcast subscriber had no waker at all, so they could
only yield and retry: `21_logship`'s request handlers did exactly that.
Two additions close it.  The missing wakers:
`xtc_chan_mpsc_set_send_waker`, `xtc_chan_mpmc_set_recv_waker`,
`xtc_chan_mpmc_set_send_waker`, and `xtc_chan_broadcast_recv_set_waker`
(on a subscriber), each fired on every change its holder could wait for
and at once when that already holds.  And the parking forms, which a
coroutine or a proc calls to wait in place: `xtc_chan_mpsc_send` and
`_recv`, `xtc_chan_mpmc_send` and `_recv`, `xtc_chan_oneshot_recv`,
`xtc_chan_demand_send_timeout`, `xtc_chan_demand_recv`, and
`xtc_chan_broadcast_recv_timeout`.  Each takes `timeout_ns` and returns
`XTC_E_TIMEDOUT` at the timeout and `XTC_E_CLOSED` on a closed channel;
off a fiber it blocks the thread, as `xtc_future_wait` does.  No
shipped name changes meaning: the non-blocking `xtc_chan_demand_send`
and `xtc_chan_broadcast_recv` keep theirs, so their parking forms take
`_timeout`, and the `try_` forms keep returning `XTC_E_INVAL` for a
closed channel.  A watch has nothing to wait for but its first value
and has no parking form; a broadcast channel still has no close.
xtc_chan(3), WAITING, has the contract; `docs/guide`'s fibers chapter
and `21_logship` use both forms.

Two behaviour changes on shipped calls come with it.  The demand
producer waker also fires when a receive makes room in a full buffer
that still has demand, and on `xtc_chan_demand_shutdown`; before, a
producer refused by a full buffer, or one waiting when the consumer
closed, was never woken.  And `xtc_chan_oneshot_send` published its
state before storing the value, so a `try_recv` racing it on another
thread could read NULL; it now stores first.  The costs: a sender
waiting on an mpsc channel makes every later receive on it pay one
full fence, and on a 48-vCPU x86-64 Linux host `bench_micro`
`chan_mpsc` is 16.2 to 16.5 ns (15.2 to 15.4 before) and `chan_mpmc`
25.4 to 25.8 ns (23.3 to 24.4).  `test_chan` and
`test_chan_mpmc_bcast` cover the calls on one loop and across loops;
`test_sim_chan` sweeps them under DST, with plant 260 for a waiter
that skips its re-check after registering.

## ADDED (2.9): placement for the loops, both pools, and the caller's own threads

A server that wanted one loop per core had to spawn a task on each loop
that called `xtc_thread_set_cpus`, and the executor kept the NUMA node it
read when the loop's thread started, so the steal order and
`xtc_batch_loop_for_device` went on using the old node after the move.
`xtc_exec_opts_t` gains `cpus` (one CPU per loop, each loop's thread
pins itself as it starts) and `place`, whose `XTC_EXEC_PLACE_CORES` puts
one loop on the first CPU of each physical core from `xtc_topology`.
`xtc_exec_create` refuses a CPU the thread may not run on with
`XTC_E_INVAL`.  A loop records its node after the pin, and again
whenever `xtc_thread_set_cpus` moves its thread.  `test_exec`
(`/m5/exec/place`) covers it.

The blocking-offload pool could not be placed at all: its threads ran
wherever the kernel put them, including on the loops' cores.
`xtc_runtime_set_blocking_cpus` gives it a CPU set, which every pool
thread pins itself to as it starts (a set, not a CPU per thread, since
the pool sizes itself), before the pool's first use; `XTC_E_STATE`
after.  `test_blocking` (`/pool_cpus`) covers it.

Linux had no way to say that batch work yields to serving work on a
shared core: `xtc_thread_set_qos` is a power class and `XTC_E_NOSYS`
there.  `xtc_thread_set_sched` puts the calling thread under
`XTC_SCHED_NORMAL`, `XTC_SCHED_BATCH`, or `XTC_SCHED_IDLE` (`SCHED_OTHER`,
`SCHED_BATCH`, `SCHED_IDLE`; Windows has NORMAL and IDLE through
`SetThreadPriority`; `XTC_E_NOSYS` elsewhere), and
`xtc_par_opts_t.sched` and `xtc_runtime_set_blocking_sched` apply one to
a pool's threads.  `test_cpu` (`/set_sched`) and `test_blocking`
(`/pool_sched`) cover them.

A consumer that ran a device waiter, a private loop, or a compute thread
had to start it with `pthread_create` and repeat what the library does
for its own threads: open the synchronous fault signals (or a fault
there dies with no dump), register the thread, name it, and place it.
`xtc_thread_spawn(opts, fn, user, &t)` does all of that before `fn`
runs, from a size-first `xtc_thread_opts_t` (`name`, `cpus`, `n_cpus`,
`sched`, `qos`); a placement the thread cannot take is the spawn's
error, with `fn` never run.  `xtc_thread_join(t, timeout_ns)` returns
`XTC_E_TIMEDOUT` with `t` still joinable when the bound runs out.
`test_thrd_wait` (`/spawn`) covers them.

## ADDED (2.9): `xtc_exec_loop_stats` says where a loop's time goes

`xtc_loop_stats_t` had only `tasks_run` and `steals`, so nothing told a
tuner whether a loop was saturated, what waited on it, or whether its
file I/O was taking the native engine.  It gains `busy_ns` and
`poll_wait_ns` (the loop thread's time outside and inside a blocking
poll, while `xtc_loop_run` or an executor worker drives it; 0 under the
simulator), `runq_len`, `aio_inflight`, `aio_native`, `aio_offloaded`,
`aio_sq_full`, and `cq_overflow` (io_uring only).  The time is charged
only around a poll that may block, so a step that never blocks reads no
clock.  `test_exec` (`/m5/exec/loop_time`) and `test_aio_loop_policy`
(`/offload_is_per_loop`) cover them.

## CHANGED (2.9): `xtc_ncpus` and `xtc_topology` differ under a CPU quota, and `xtc_cpu_quota` says so

`xtc.h` and `xtc_thread.h` said `xtc_topology` lists exactly the CPUs
`xtc_ncpus` counts.  Under a cgroup v2 CPU quota that is not so, and
should not be: a quota is a share of time over the CPUs the process may
run on, not a set of its own.  Measured on a 48-CPU host: plain, 48 and
48; under `taskset -c 0-5`, 6 and 6; under `systemd-run --scope -p
CPUQuota=400%`, 4 and 48.  The behaviour is unchanged and the two
comments and pages now say so.  A program could not tell the second
case from the third, which call for different plans (pin 4 loops, or
run 4 unpinned), because the quota was internal.  `xtc_cpu_quota()`
reports it as a CPU count (0: none; `XTC_E_NOSYS` off Linux; 0 under
the simulator).  `test_cpu_cgroup` (`/m1/cpu_cgroup/cpu_quota_public`)
covers it, and `examples/36_compute` leaves its compute thread unpinned
under a quota smaller than the list.

## CHANGED (2.9): a storage engine's durability calls are in `xtc_fs` and `xtc_aio`

A storage engine on libxtc made its durability calls outside the
library: `06_sqlxtc` opened its log with a raw `open(... | O_DSYNC)`,
turned direct I/O on later with `fcntl(F_SETFL, O_DIRECT)`, because
`XTC_FS_DIRECT` existed only at the open, and the simulator's crash
models could not see either.  `XTC_FS_DSYNC` opens a descriptor whose
every write is durable when it returns (`O_DSYNC`, Windows
`FILE_FLAG_WRITE_THROUGH`), and under the simulator the write-back,
per-file and sector crash models keep such a write as if an fdatasync
had followed it (`test_sim_sector_crash`: DSYNC; plant 253).
`xtc_fs_set_direct(fd, on)` switches direct mode on an open descriptor
(`test_dio` `/m1/dio/set_direct`; `XTC_E_NOSYS` where the file system
has no direct I/O, and on Windows).  `xtc_aio_fallocate` (allocate,
allocate past the size, punch a hole) and `xtc_aio_sync_range` (start,
or start and wait for, a range's write-back) park the fiber on the
blocking pool, and `xtc_fs_fadvise` passes read-pattern advice
(`test_aio` `/aio/space`, `/aio/space_offload`, `/aio/fadvise`).
`xtc_aio_submitn` takes reads, writes and syncs in one call, with
`XTC_AIO_LINK` chains (`IOSQE_IO_LINK` on io_uring, one pool job per
chain elsewhere), so a group commit's write and fdatasync are one
submit and one park (`test_uring_batch` `/uring_batch/submitn`,
`test_aio` `/aio/submitn`, `test_sim_aiolink`; plant 254).
`xtc_iosched_flush` issues its batch through it: before, each queued
write was issued and waited for in turn, so the batch size its tuner
evolved never changed the queue depth.
`xtc_aio_sync_dir(path)` is `xtc_fs_sync_dir` for a fiber (a pool
job that opens and fsyncs the directory), and under the simulator the
namespace crash model keeps what it made durable (`test_sim_aiofs`,
odd writers; plant 255).  `xtc_bdev_mem_align` reports the buffer
alignment a device handle's transfers need, and `xtc_bdev_get_fd` lends
its descriptor to an fd-based facility such as `xtc_iosched`; before,
a caller guessed the alignment and could not batch writes to a device
(`test_bdev` `/m2/bdev/roundtrip`; `25_pageio`'s backup).

## ADDED (2.9): `xtc_net_send_zc` sends without the kernel copying the buffer

`xtc_net_send_zc(fd, buf, len, &n)` sends from `buf` with io_uring's
`IORING_OP_SEND_ZC` (Linux 6.0 and later) or, on the other Linux
backends, `MSG_ZEROCOPY`, and returns only once the kernel has released
the buffer, so the caller may reuse it at once; elsewhere it is a
copying send with the same result.  Nothing may write the buffer while
the call runs (`test_net` `/m2/net/send_zc`: the buffer is overwritten
the moment each call returns, and the peer must still see the bytes
that were sent).

## ADDED (2.9): `xtc_net_udp_sendn` and `xtc_net_udp_recvn` move datagrams in batches

`xtc_net_udp_sendto` and `xtc_net_udp_recvfrom` move one datagram per
system call, and resolve or print the peer's address on every call.
The batch calls take an array of size-first `xtc_net_dgram_t` (buffer,
length, peer, and on receive the byte count and a truncation flag) and
move up to 1024 datagrams per call: sendmmsg(2) and recvmmsg(2), 32 per
system call, on Linux and FreeBSD, one call per datagram elsewhere and
under the simulator.  The peer is a binary `xtc_net_addr_t`, filled
once from a numeric address (`xtc_net_addr_set`), printed on demand
(`xtc_net_addr_get`), and copied from a request to its reply as it is.
`xtc_net_udp_recvn` returns what has arrived once one datagram is in;
its wait returns `XTC_E_TIMEDOUT` (`test_net_udp` `/m2/net_udp/udp_batch`).

## ADDED (2.9): `xtc_net_sendfile` sends a file range to a socket

A server that streamed a file to a socket read it into a buffer and
sent the buffer, because the only sendfile call was
`xtc_tls_sendfile`, for a kernel-TLS connection.
`xtc_net_sendfile(sock, file_fd, off, len, &n)` is sendfile(2) on Linux
and FreeBSD (its signature there differs, and is handled), and a read
and send through a buffer of its own elsewhere and under the simulator.
A full socket parks the fiber; a peer that has gone is
`XTC_E_SYS(EPIPE)`, not SIGPIPE, though sendfile(2) takes no
`MSG_NOSIGNAL` (`test_net` `/m2/net/sendfile`).

## FIXED (main, 2.1.14), security: `xtc_net_unix_recv_creds` reported an unknown sender as root

`xtc_net_unix_recv_creds` returned `XTC_OK` with uid and gid 0 whenever
it could not read the peer's credentials: always on Windows, illumos,
OpenBSD, NetBSD, and (because the macOS branch tested a FreeBSD-only
macro) macOS; when the kernel refused the query; and on Linux for a
descriptor with no UNIX peer, where the kernel answers -1 and the call
passed it through.  0 is root, so a server that authorized a request by
comparing the uid against 0 or an allow list containing root admitted
every sender on those platforms.  xtc_net(3) documented the 0.

The call now fails closed.  When it cannot name the sender it returns
`XTC_E_NOSYS` (no mechanism on the platform), `XTC_E_SYS(errno)` (the
kernel refused), or `XTC_E_SYS(ENOTCONN)` (no UNIX peer, which on
FreeBSD and macOS also covers an IP socket, where the same option
number reads `IP_OPTIONS`), and sets the uid and gid to `UINT32_MAX`.
The bytes were still received: `*out_n` and the buffer are valid, the
sender is unknown.  A caller that reads the data on any return other
than `XTC_E_AGAIN` keeps working; one that granted on `XTC_OK` alone
is now safe.  On 2.1.14 the codes are `XTC_E_NOSYS` and
`XTC_E_INTERNAL` (2.1 has no `XTC_E_SYS`).  `test_net`
(`/m2/net/uds_creds_fail_closed`, a UDP socket) covers it, and
`/m2/net/uds_listen_dial` now checks the uid and gid it gets on Linux,
FreeBSD, and macOS against the process's own.

## FIXED (main): a killed `xtc_xproc_link` caller left its child running

`xtc_xproc_link` promises that the child shuts down when the linking
fiber dies, not only when the parent process does.  Only the second
happened.  The parent mirrors the child in a shadow proc that traps
exits, and the shadow parked in a wait for the child that does not
read mail, so the linker's EXIT sat in its mailbox unread and the
child kept running, as long as the parent lived.  Found by
`examples/30_sandbox`, whose session renderer outlived a killed
session.

The shadow now reads its mailbox between 100 ms waits for the child
(between relay slices when it relays), and a linked caller's abnormal
exit (a kill or a nonzero code) shuts the write side of the parent's
end of the channel.  The child's pump reads that as end-of-channel and
takes the path a dead parent produces: NOCONNECTION to the root, a
cleanup window for a root that traps exits, exit status 240.  A normal
exit of the linker does not, as with `xtc_link`.  Frames the child
sends after the shutdown still reach a relay.  On Windows the shadow
shuts the socket's send side and the child's reader thread sees the
end.  `test_xproc` (`/m10.10/xproc/link_linker_dies`) covers both
exits.  2.1 has no `xtc_xproc_link`.

## FIXED (main, 2.1.14): a callback's payload sat at an odd address

`xtc_svr`, `xtc_fsm` and `xtc_lrlock` hand user code a pointer into a
frame of their own, and the frame put a header ahead of the payload: an
fsm event at offset 1, an fsm call at 21, an svr call at 10 (from a
plain thread) or 26 (from a proc), an svr cast at 1, and an lrlock op
replayed at publish at 4 (mod 8).  A selective receive's predicate saw a
small message inside its envelope, at 8 (mod 16).  A callback that read
its payload the natural way, `*(const int *)msg`, made a misaligned
load: undefined behaviour in C, which UBSan's alignment check reports
(it caught it in `test_sim_fsm` and `test_sim_lrlock`), a fault on a
strict-alignment host, and a misaligned atomic if the callback used one.
Nothing documented the payload as unaligned.

The frames never leave the process, so their layout changed: each
header is padded to 16 bytes, the lrlock log's entries are 16-aligned,
and the envelope's inline payload sits at offset 64.  On a 64-bit target
every payload a callback, a receiver or a predicate is handed now starts
aligned for any fundamental type, whatever address the sender passed,
and xtc_proc(3) (DELIVERY), xtc_svr(3), xtc_fsm(3) and xtc_lrlock(3)
say so.  A type stricter than `max_align_t` is still never guaranteed.
Code that must also run against an older release should keep copying
the payload out with `memcpy`.  `test_fsm` (`/fsm_payload_aligned`),
`test_svr` (`/payload_aligned`), `test_lrlock`
(`/lrlock_replay_aligned`) and `test_proc` (`/recv_payload_aligned`)
send from every source offset 0..7 and read a `uint64_t` and a
`long double` from the pointer they are given.

`xtc_slab_create` also took an `align` below 8, or one that is not a
power of two, and then linked free slots through misaligned pointers;
it now raises one below 8 to 8 and refuses the other with
`XTC_E_INVAL`, as it does a shared-memory `shm_base` off that alignment.

## FIXED (main): `xtc_barrier` did not say what a wait costs, or point compute pools at `xtc_par`

A program that builds a fork-join compute pool from OS threads reaches
for `xtc_barrier`, and neither `xtc_sync.h` nor xtc_sync(3) said what
that costs: every `xtc_barrier_wait` takes the barrier's mutex to
arrive, so a round's arrivals take one lock in turn, and the release
waits for the last party, so one that has lost its CPU holds up the
rest.  Every party but the last takes the mutex again when it is
released, so a round's wakes take the lock in turn too.  The `spin_ns`
budget polls only after the locked arrival, and a party that polled
takes the mutex again after the poll, even when it saw the release.  A
round's cost grows with the number of parties; davros (report 58)
measured a barrier pool several times slower than `xtc_par` at 12 and
48 threads, with or without a spin budget.  The barrier is unchanged,
and both documents now say this and send fork-join compute on OS
threads to `xtc_par`, whose join waits only for the workers that took
part.

## FIXED (main): `xtc_pg_wake` was documented to end a member's `xtc_recv`

xtc_pg(3) and `xtc_pg.h` said `xtc_pg_wake` makes each member's
current or next `xtc_recv` or `xtc_proc_wait_fd` return.  Only
`xtc_proc_wait_fd` does: `xtc_pg_wake` is an `xtc_proc_wake` per
member, and `xtc_recv` absorbs a wake and keeps waiting, as
`xtc_proc_wake`'s own contract says.  A member that waited for the
nudge in `xtc_recv` waited to its timeout.  The behaviour is unchanged
and the two documents now say a member that must see the wake parks in
`xtc_proc_wait_fd`.  `test_pg` (`/m10.6/pg/wake_recv`) pins it.

## CHANGED (2.8): `xtc_proc_loop` names the calling fiber's loop

A fiber had no public way to learn which loop it ran on.  A program that
created the loop passed it along, but the root of
`xtc_xproc_child_main` runs on a loop the library made inside the
child, and a coroutine of `xtc_exec_async` on whichever loop the
executor chose, so neither could spawn a helper beside itself.  Found
by `examples/30_sandbox`, whose archive expander did its work in the
root alone for that reason.  `xtc_proc_loop()` returns that loop, a
proc's or a coroutine's, and NULL off a fiber.  A migratable proc can
move at any yield, so for one the answer holds until its next yield.
`test_proc` (`/m8/proc/proc_loop`) covers a proc, a coroutine, and a
plain thread.

## CHANGED (2.8): per-pair message order is a contract, and the simulator keeps it

Messages from one sender to one receiver arrive in the order sent, and
a proc's DOWN and link EXIT reach a watcher after every message that
proc sent it.  Real builds always behaved this way; `xtc_proc(3)` now
states it under DELIVERY, with its scope (a sender is a proc by pid,
migrated or not, or a plain thread; no order across senders).

`xtc_sim_net_latency` used to give every cross-loop message its own
latency, so a later message of a pair could overtake an earlier one,
and a DOWN the dead proc's last message: orders no real build
produces.  It now keeps the pair's order (each message still draws its
latency, and is delivered no earlier than the pair's previous one), so
the same seeds draw the same numbers and only the per-pair order
moves.  A DST test that turned latency off, or reordered on receipt,
to work around this can drop the workaround.  `xtc_svr_call`,
`xtc_fsm_call` and a `wait_children` supervisor start lost their
simulator-only 25 ms grace for a reply or acknowledgement overtaken by
a DOWN.

## FIXED (main, 2.1.14): a lock released before an aborted waiter ran was granted to it, and lost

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
refused.  Found by `examples/28_inventory`, whose two transfers deadlock
on one loop.

A release now skips an aborted waiter, a new request is not held back by
one, and the waiters behind it are promoted when it leaves the queue.
`test_lockmgr` (`/m13/lockmgr/aborted_waiter_not_granted`) covers both.

## FIXED (main, 2.1.14): the allocation auditor charged a process for the library's own caches

`xtc_alloc_audit_proc_leaks` attributes each live allocation to the
process that was current when it was made.  The library grows its own
tables and caches on whatever fiber happens to be running, so a process
that freed everything of its own was still reported holding memory after
it was reaped: the first process to sleep grew the loop's timer heap
(128 bytes), a process that spawned 300 children was charged their task
structures (300 allocations, 57,600 bytes) and the process table's
growth, and the first process to send was charged the message caches
(13,544 bytes in `examples/27_tenants`).  A leak check over a real
program failed for no leak.

Those allocations are now the library's: a thread-local bracket around
each site makes the auditor record them under the none pid.  What a
process owns and must free (a received message, its memory contexts) is
still charged to it.  xtc_alloc_audit(3) lists both.  `test_alloc_audit`
(`/m9/alloc_audit/library_caches_unowned`) covers it.

## FIXED (main, 2.1.14): a process-local slab offset named another object once the cache grew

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

## CHANGED (2.8): the library's own messages are never refused for a full mailbox

A mailbox's `mailbox_cap` now refuses only the application's own
traffic.  Every message libxtc sends on its own account passes the cap
(and, under the simulator, the `proc.mbox.spurious_full` buggify and a
partition), and the protocol that sends it bounds it instead: a DOWN or
link EXIT (one per link or monitor), a ROOM notice, a start
acknowledgement, an svr, fsm or add_child reply (one per call), the
`XTC_APP_SHUTDOWN_MSG` drain request (one per child per shutdown), a
stop kick (one per stop), and the registry reaper's enrolment (one per
monitored entry).  `xtc_proc(3)` lists them under ADMISSION, and
`xtc_proc.h` has the same table above `xtc_send`.

Three of these were capped through 2.7, so what a program sees changes:

- `xtc_svr_stop`, `xtc_fsm_stop` and `xtc_sup_stop` against a mailbox
  at its cap: the stop kick was refused and the stop waited up to the
  100 ms receive poll.  The stop is now prompt.
- `xtc_reg_put(..., XTC_REG_MONITOR)` with the reaper's mailbox at its
  cap returned `XTC_E_AGAIN` and rolled the entry back.  It now
  succeeds.  `XTC_E_AGAIN` or `XTC_E_RESOURCE` still means a reaper
  that exited meanwhile, or no memory.
- `xtc_sup_add_child` against a supervisor whose mailbox is at its cap
  returned `XTC_E_INTERNAL`.  The request is the caller's own traffic
  and still refused there, but now as `XTC_E_AGAIN`, with nothing
  queued: retry.

The requests the library carries for a caller (`xtc_svr_call`,
`xtc_svr_cast`, `xtc_fsm_call`, `xtc_fsm_cast`, `xtc_sup_add_child`),
each member of an `xtc_pg_send`, and the frames an `xtc_xproc` relay
forwards are still refused at the cap like `xtc_send`; a relay waits
for room rather than dropping the frame.

## CHANGED (2.8): `#include <xtc.h>` declares the whole stable API

`xtc.h` used to declare only the base (version, error codes, the
allocator, clocks), so a program that included it and named
`xtc_loop_t` failed to compile.  It is now the umbrella: the base
declarations moved to `xtc_base.h`, which every header includes, and
`xtc.h` includes `xtc_base.h` and every stable header.  The
experimental headers are included only when the program defines
`XTC_EXPERIMENTAL` before `xtc.h`, or by name.  A program that includes
subsystem headers keeps compiling unchanged.

The fault-containment declarations (`xtc_fault_guard_install`, the
`xtc_proc_recovery_*` family, `xtc_proc_critical_enter` and `_leave`,
`xtc_proc_at_exit`, `xtc_proc_mctx`) moved from `xtc_proc.h` to the new
`xtc_recovery.h`, which `xtc_proc.h` includes.  `xtc_recovery_buf_t` is
now an opaque struct: it was a typedef of `sigjmp_buf`, which made
every header that reached `xtc_proc.h`, and so `xtc.h`, fail to compile
under strict `-std=c11` with no POSIX feature macro.  Every installed
header now compiles alone under `-std=c11 -pedantic`.  A program that
used the type as a `sigjmp_buf` itself (passed one to `sigsetjmp`, or
declared one) no longer compiles; `xtc_proc_recovery_arm()` is the way
to arm the frame, and the type was never meant to be held.  The
translation unit that expands `xtc_proc_recovery_arm()` still needs the
POSIX `<setjmp.h>` surface (`-std=gnu11`, or `_POSIX_C_SOURCE`).  The
shared library's ABI does not change (libabigail: no change).

## FIXED (main): `xtc_accel_wait_fence` refused a coroutine

`xtc_accel.h` says the call parks the calling fiber, and a coroutine
(`xtc_coro_spawn`) is a fiber, but the wait went through
`xtc_proc_wait_fd`, which refuses anything that is not a proc.  From a
coroutine it returned `XTC_E_INVAL` at once, so a fence that signalled
later was never seen.  A coroutine now parks its task on the fence fd
until it fires or the timeout runs out, as a proc does.  An internal
fence wait of `xtc_batch` that is ended by a stop request still runs on
the batch driver, which is a proc, so it is unchanged.  `test_accel`
(`/m13/accel/wait_fence_coroutine`) covers a timeout and a signal from
a sibling coroutine; before the fix it got `XTC_E_INVAL`.

## FIXED (main, 2.1.14): an lwlock's holder was the thread, not the fiber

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
`xtc_lwlock_try_acquire` can now return `XTC_E_NOMEM` there, without
taking the lock.  `test_lwlock` covers it (`/m13/lwlock/fiber_holder`,
`/fiber_track`, `/fiber_migrate`).

## FIXED (main, 2.1.14): a staged `xtc_tnt` I/O op in flight at the stop leaked its argument block

A staged I/O op (`xtc_tnt_submit_recv`, `xtc_tnt_io_send`,
`xtc_tnt_io_send_owned`, `xtc_tnt_submit_close`) runs in a courier
fiber that parks on the fd with a 48-byte argument block, and with the
buffer of an `xtc_tnt_io_send_owned`.  A runtime stopped while a courier
waited (`xtc_tnt_stop` with a recv outstanding, the normal state of a
server's connection) freed the fiber with its loop and leaked the
block and the buffer.  LeakSanitizer reported it for the new
`examples/08_tnt` self-test.  The shard now keeps its couriers' blocks
on a list, as it already did for armed timers, and frees what is left
when it is destroyed (`test/tnt/test_tnt_timer_stop.c` now stops with a
recv in flight; it failed under LeakSanitizer before).

## FIXED (main, 2.1.14): network, TLS, and other library waits blocked a coroutine's loop, or spun off a fiber

The library's own fd waits and poll loops decided whether to park the
caller by asking whether it had a pid, as `xtc_blocking_run` did.  A
coroutine (`xtc_coro_spawn`, `xtc_exec_async`) is a fiber with no pid,
so from a coroutine the `xtc_net_*` waits (`xtc_net_recv_frame`,
`xtc_net_send_frame`, `xtc_net_dial_deadline` and the other partial-I/O
waits), `xtc_tls_handshake_deadline`, and `xtc_fs_watch_wait` blocked
the loop thread in poll(2), and `xtc_exit_pid_deadline`,
`xtc_send_wait`'s retry, the arena-group reap wait, and the app drain
waits slept the loop thread.  A 300 ms `xtc_net_recv_frame` wait from a
coroutine gave another coroutine on the loop 0 turns; from a process,
4,122,880.  The poll loops that called `xtc_proc_sleep` whatever the
caller was spun on a plain thread instead, because it refuses one:
`xtc_fsm_join` off a process burned a CPU for as long as it waited and
returned a timed join at once, and `xtc_osproc_wait` off a fiber did
the same (a child that ran 1 s cost 992 ms of CPU).

A coroutine now parks on the fd, or on a timer, like a process, and a
plain thread sleeps.  `test_net_frame` (`/m2/net_frame/coroutine`),
`test_tls_server` (`/m18/tls_server/handshake_deadline`), `test_fsm`
(`/m10.5/fsm/fsm_join_off_proc`), and `test_osproc`
(`/m10/osproc/wait_off_fiber`) cover it.

2.1.14 has the fix for the waits 2.1 has: the `xtc_net_*` frame calls,
`xtc_exit_pid_deadline`, the arena-group reap wait, the app drain
waits, `xtc_fsm_join`, and `xtc_osproc_wait` (2.1 has no
`xtc_tls_handshake_deadline`, `xtc_fs_watch_wait`, or `xtc_send_wait`).

## FIXED (main, 2.1.14): `xtc_xproc_send` returned success for messages the child then dropped

The child side of an `xtc_xproc` channel runs a pump that reads each
frame the parent sent and puts it in the child root's mailbox.  It
offered each frame once, as an ordinary send under the root's
`mailbox_cap`, and freed it when the mailbox was full.  The parent's
`xtc_xproc_send` had already returned `XTC_OK`, so nothing reported the
loss: 6000 one-byte messages sent to a root that was busy for a moment
arrived as 4096, the default cap, in 3 of 3 runs.  The other direction
has always waited for room (xtc_xproc(3), "Back-pressure reaches the
CHILD").

The pump now waits for room the same way, on POSIX and on Windows.
Parked there it stops reading the channel, the channel fills, and the
parent's `xtc_xproc_send` blocks until the root catches up.  A root that
exits ends the wait, and the child process exits as before.  A message
carrying a descriptor is still offered once, in both directions, as
xtc_xproc(3) describes.  `test_xproc` covers it
(`/m10.10/xproc/to_child_backpressure`); `xtc_xproc` is not available
under the simulator, so no DST tier can see it.

## FIXED (main, 2.1.14): a drain did not ask a child whose mailbox was full

`xtc_app_shutdown` asks each static child to finish by sending it
`XTC_APP_SHUTDOWN_MSG`, and a nested supervisor (`xtc_sup_child_main`)
passes the request on to its own children.  Both sent it as an ordinary
message under the child's `mailbox_cap` and discarded the result.  A
child at its cap when the drain began never got the request: the
supervisor waited out `drain_ns` and then force-cancelled it, so a busy
service lost its chance to finish cleanly exactly when it was busy.  A
probe with a child at a cap of 4 kept full by a sender was forced in 5
of 5 runs.

The request now takes the admission of the library's own messages
(see CHANGED (2.8) above): it passes a full mailbox and the simulator's `proc.mbox.spurious_full` buggify, and
only a child that has exited refuses it.  It is bounded at one per child
per drain (one shutdown per app; a nested supervisor passes on only the
first request it gets).  `test_app` (`/m10.5/app/shutdown_full_mailbox`),
`test_sup` (`/m10/sup/nested_drain`), and the DST tier
`test_sim_sup_child` (planted bug 240) cover it.

## FIXED (main, 2.1.14): `xtc_unlink` left the other end of the link

A link is two entries, one in each proc, and `xtc_link` and
`xtc_proc_spawn_link` add both.  `xtc_unlink` removed only the caller's.
So after a proc unlinked a peer, the peer's exit still reached it: a
proc that does not trap exits was killed by the peer's abnormal exit,
and a proc that traps exits got an EXIT message for it.  Found while
writing examples/24_sessions, whose listener unlinks a session it is
about to stop so that only the monitor's DOWN reports it.

`xtc_unlink` now drops both entries, each under its proc's table lock
(the lock `xtc_link` already took for the peer's list; it now takes it
for the caller's list too, since a peer's unlink edits that list from
the peer's loop).  An EXIT already queued for the caller stays queued.
`test_proc` covers it (`/m8/proc/link_semantics`, cases d), and
`test_proc_link_race` unlinks across loops while the peer exits.

## FIXED (main, 2.1.14): a finished task's park woke the next task spawned on the loop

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

## FIXED (main, 2.1.14): `xtc_blocking_run` from a coroutine ran fn on the loop thread

`xtc_blocking_run` decided whether its caller was a fiber by asking
whether it had a pid.  A coroutine (`xtc_coro_spawn`, `xtc_exec_async`)
is a fiber with no pid, so from a coroutine the call ran fn inline on
the loop thread, which its header and xtc_blocking(3) say it never does.
Every `xtc_aio_*` call that takes the blocking pool from a coroutine (a
loop told to offload with `xtc_loop_set_aio_offload`, a backend with no
native file I/O, an io_uring submission that falls back) then stalled
every other fiber on its loop for the length of the system call.
Measured with 4 KiB direct random reads from 128 fibers on one epoll
loop: 8,102 reads per second as coroutines, one at a time, against
163,086 as processes.  A host-name lookup
from a coroutine with no deadline took the same inline path.

The test is now whether there is a running fiber, and a coroutine parks
on the pool like a process.  `xtc_blocking_run_off_loop` refuses a
coroutine with `XTC_E_INVAL`, as it refuses a process.  `test_blocking`
covers it (`/m9/blocking/coroutine`).  The blocking pool runs fn
synchronously under the simulator, so no DST tier can see this.

## CHANGED (2.8): `xtc_exit_pid_deadline` is `xtc_exit_pid_timeout`

`xtc_exit_pid_deadline` took a relative `timeout_ns`, not a deadline,
and checked once for a negative one where every other wait in libxtc
waits.  2.8 adds `xtc_exit_pid_timeout`, which takes the same
arguments and follows the rule `xtc_base.h` now states for every
`timeout_ns`: `XTC_FOREVER` waits until the kill lands or is deferred,
`XTC_NOWAIT` checks once, a positive value bounds the wait.  The old
name is deprecated (docs/deprecations.md) and keeps its contract,
a negative timeout included, until 3.0.  `test_proc`
(`/m8/proc/exit_pid_deadline`) waits with `XTC_FOREVER` and fails
against the old rule; `test_deprecated_bridge` checks the old name.

`xtc_arena_group_discard` also checks each member once for a negative
timeout.  It keeps that contract, and its comment in `xtc_mctx.h` now
names it as the exception to the rule.

## CHANGED (2.8): `xtc_send_owned_dtor` and `xtc_svr_cast_dtor` report an owned message nobody took

davros report 42.  When a proc dies, libxtc frees every message left in
its mailbox and save queue.  For an `xtc_send_owned` buffer that frees
the buffer, and if the buffer carried ownership of something else (a
reservation, a pointer to a heap object), that leaked, with no word to
the sender or to the receiver's successor.  An `xtc_svr` server's
at-exit hook could drain its mailbox, but a cast arrives in `xtc_svr`'s
private frame, and a proc freed by loop finalization runs no hook at
all.

Two functions in the new `XTC_2.8` node answer it.
`xtc_send_owned_dtor(to, buf, size, dtor, ud)` is `xtc_send_owned`
whose payload goes to `dtor(buf, ud)`, exactly once, instead of being
freed, whenever libxtc frees the message untaken: the target exits with
it queued, its loop is finalized with it queued or in flight, or a
delayed simulator delivery finds the target gone.  A receiver that
takes it gets `buf` as usual and `dtor` never runs; a refused send
leaves `buf` with the caller.  `xtc_svr_cast_dtor(target, msg, size,
dtor, ud)` moves the caller's own `msg` in with no copy and no frame:
`handle_cast` is called with `msg` itself, and `dtor(msg, ud)` runs if
no callback was ever handed it, a cast in hand but not yet dispatched
when the server exits included.  The destructor runs on whatever thread
frees the message, with no libxtc lock held; it must not block, and it
may call `xtc_send`.

The rule for loop finalization, which the report asked to be written
down: a proc freed by loop finalization runs no `xtc_proc_at_exit` hook,
and its queued plain owned payloads are freed unread.  The destructor
variants are the way to learn of them.

## FIXED (main, 2.1.14): a server's reply to a caller with a full mailbox was lost

davros report 41.  `xtc_svr_reply`, `xtc_fsm_reply` and the
supervisor's reply to `xtc_sup_add_child` sent the reply to an
in-process caller as an ordinary message, under the caller's
`mailbox_cap` and the simulator's `proc.mbox.spurious_full` buggify.
When the caller's mailbox was full the reply was refused, freed, and
lost.  The caller waits on the reply's tag with the server monitored,
so it saw neither the reply nor a DOWN: a call with a timeout failed
with `XTC_E_AGAIN` after it, which reads as a slow server, and a call
with no timeout (-1) waited forever.  `xtc_sup_add_child` returned a
spurious `XTC_E_AGAIN` after its 5 s wait.

The three replies now bypass the cap and the buggify, as a DOWN does:
only a caller that has exited refuses one.  The bound is the caller's,
not the traffic's: a proc waits for one call at a time, and each wait
drops replies with a stale tag.  Under the simulator a reply also
crosses a partition and takes the net latency without a mailbox slot,
as a DOWN.  The reply is not a sys message: `xtc_msg_info_t` still sets
`XTC_MSG_SYS` only for a DOWN, link EXIT, ROOM, or start ack.
`test_svr_edge`, `test_fsm`, and the DST tier `test_sim_svr_full`
(planted bug 229) cover it.

## FIXED (main, 2.1.13): a failed fsync of the sqlxtc log's directory lost acknowledged commits

The sqlxtc example makes a new log file's name durable with an fsync of
the directory holding it, and ignored that fsync's result (and a failure
to open the directory).  On main the segmented log does it for every new
segment: the roll's own create, the segment made ahead of a roll, and
the open's first segment and directory.  When the fsync failed, the roll
succeeded, commits went into the new segment and were acknowledged, and
a crash that lost the directory entry lost them, with every call and
the next open returning success and nothing logged.  Measured with every
directory fsync failing with EIO and the names made after the fault lost
in the crash: 385 of 440 acknowledged commits lost at the log level (16
KiB segments) and 1188 of 1400 acknowledged rows through the engine (64
KiB segments).  On 2.1.x the one-file log's only directory fsync follows
the rename that installs a compacted log (every checkpoint, the
rebuild open, and the clean close): a crash that undid that rename lost
every commit acknowledged after the checkpoint (100 of 100 in the
probe).  On main the manifest's own rename already fail-stopped on
this.

The directory fsync now reports its result, logged at WARN with the
directory and the error, and a commit never goes into a file whose name
may not be durable.  A roll whose fsync fails fail-stops the log, so the
commit that needed the new segment fails with an I/O error, as after a
failed log write.  A segment made ahead of a roll is dropped instead,
and the roll then creates and syncs the segment itself.  The open fails
with an I/O error, and it now syncs the directory before it appends to
an existing log, so a store left by a process that fail-stopped this way
opens only once the names are durable.  A compaction whose fsync after
the rename fails fails the checkpoint and fail-stops the log.  The
retention unlinks of old segments only report a failure and retry later:
a segment a crash brings back is below the point recovery starts from.
`examples/06_sqlxtc/test_wal_dirsync` covers it on both lines (on 2.1.x,
the compaction).  No planted bug: the log's directory fsync is a raw system
call that the simulator's namespace crash model does not see, so no DST
tier reaches it yet.

## FIXED (main): damage to the sqlxtc log read as a torn tail dropped acknowledged commits

The sqlxtc example's open ends the newest log segment at its first frame
that does not check, and decides whether that stop is a torn tail (what
a crash or a power cut leaves: end the log there) or damage at rest
(refuse the store).  It looked past the failing frame only for the frame
carrying the next LSN, and called the stop a tear when it found none or
when the bytes between held an all-zero 512-byte sector.  Three kinds of
damage at rest passed for a tear, and the open returned success with
acknowledged commits missing and no message.  Measured on a 60-commit
segmented log: a flipped bit in the newest durable frame opened with 59
of the 60 commits; flipped bits in two or three adjacent frames in the
middle opened with 29; the aligned 4 KiB block holding frame 30 zeroed
(a lost or misdirected write) opened with 18.  The DST tier
test_sim_sqlxtc_rot failed 16 of seeds 1 to 400, all on the newest
frame.  One damaged frame with whole frames after it was already
refused.

The open now refuses all of those, in three steps.  A failing frame
whose stamps and last byte are all present was written in full (a write
cut short leaves a zero sector, and every sector of a frame holds a
stamp or its last byte), so it changed at rest.  The search past the
stop takes a frame carrying any later LSN, so a second damaged frame no
longer hides the whole ones after it.  And the log now says where a
write ended: a flush that starts once everything before it is durable
writes its first frame with a second stamp value, `0x5A`, so a failing
frame before such a frame was durable, and is damage whatever its bytes
hold.  A power cut inside one write leaves no marked frame after its
hole, so a real torn tail is still cut, and test_sim_sqlxtc_sector
(power cuts that keep any subset of the unsynced sectors) still opens
every store in 400 seeds.

What still reads as a tear: damage that leaves an all-zero sector in
the frames of the last group commit (no marked frame follows it), and a
flipped bit in the newest frame's length field that makes the frame
claim more bytes than were written.  Each loses at most the frames from
the damage to the end of the log, normally the last group commit, and
the open reports at WARN the whole frames it discards.

The segment header is now version 3, which allows the second stamp
value as a frame's first stamp.  Logs of version 1 and 2 open and are
read with their own rules (version 2 cannot mark a flush, so a zeroed
block in it still reads as a tear), and the open starts a version 3
segment before the first commit, after the page file's clean flag is
cleared, as the version 2 upgrade does.  Every older build, the
v2026.12.04 release included, refuses a version 3 segment (`no valid
segment header`): a store this build has written cannot be opened by an
older one.  test_wal_seg (segments built byte by byte),
test_sim_wal_stamp (a flip in the newest frame and a zeroed block before
a flush mark), and test_sim_sqlxtc_rot, now in the default DST run with
its 16 seeds pinned, guard it, with planted bugs 222, 223, and 228.  Not
for 2.1.x: the LTS sqlxtc has the one-file log, whose open ends the log
at the first frame that does not check, wherever it is.

## FIXED (main, 2.1.12): sqlxtc readers past 256 connections read unpinned, and GC reclaimed versions under them

The sqlxtc example's version GC frees a version once no live snapshot
can reach it, and it learns the live snapshots from a registry of 256
slots.  Since 1.59.0 (the lock-free registry) a connection claims a slot
at its first statement and keeps it until it closes, and the server
admits up to 1000 connections by default (`--max-clients`).  The
connection that found all 256 slots claimed read without a pin, so the
GC and the inline autovacuum could reclaim a version the statement was
about to read: a SELECT missed rows, and an autocommit UPDATE could find
no row to change and report success.  Measured with 256 idle connections
holding the slots: autocommit SELECTs on another connection missed rows
in 264 to 610 of their reads in 2 s, every run.  A store with fewer
than 257 connections open at once that had each run a statement was not
affected.

Such a connection now pins its snapshot on an overflow list that the
horizon scan reads as well as the slots; the scan stays lock-free until
the registry first fills.  `examples/06_sqlxtc/test_snap_full` covers
it, and planted bug 221 (the scan skips the list) is caught by
`test_sim_sqlxtc_gc`.

## FIXED (2.7.0): `xtc_rcu_synchronize` sleeps as soon as its spin ends

A thread's `xtc_rcu_synchronize` behind a slow reader spins for 50 us
and then sleeps until the reader wakes it.  When the 50 us ran out it
yielded the CPU once more before it slept, and on a CPU busy with other
runnable threads that yield could last a whole scheduler quantum: 94 ms
under FreeBSD's ULE.  A reader that left meanwhile found no sleeping
writer to wake, so the call returned up to a quantum after the reader
left.  2.7 sleeps as soon as the spin ends.  On FreeBSD 15.1 in a 2-CPU
cpuset, with 8 threads running short read sides beside the writer, the
call returned more than 50 ms (up to 128 ms) after the reader left in
13 of 20 runs; with the fix it returned within 6 us in all 20.  A woken writer on a host
with every CPU busy can still wait a time slice before it runs, which
is the scheduler's doing, so `test/m13/test_rcu` `/synchronize_parks`
no longer runs more threads than there are CPUs: it failed 42 of 60
runs in that cpuset and 4 of 60 on all 8 CPUs, and now passes 60 of 60
on each.

## FIXED (2.7.0): two cross-loop messaging slowdowns from 2.5, and what the fix costs

2.5 made `micro_proc_send_recv` about 4% slower and `hop_cross_2x64`
about 7% slower than 2.4, with almost no new instructions on either
path (about 34 a round trip).  Both were measured on a 96-vCPU
bare-metal x86-64 host.

`micro_proc_send_recv` was instruction-cache placement: unrelated 2.5
code moved more than eight of the round trip's hot lines into one
8-way L1 instruction-cache set.  2.7 marks the round trip's functions
hot (`__attribute__((hot))`, gcc and clang), so the linker keeps them
together; across eight code layouts the cell now runs at 689 to 700 ns,
against 706 to 734 ns for 2.4.

`hop_cross_2x64` was contention on a receiving proc's mailbox lock,
which an unrelated code move pushed into a regime of 0.3 to 0.5 futex
calls a hop.  2.7 makes that lock an adaptive mutex with glibc (a
thread that finds it held spins briefly before it sleeps): 0.001 futex
calls a hop, `hop_cross_2x64` 9% faster than 2.4 and 17% faster than
2.6, at every layout tried.  It has two costs, both measured: in a
process with a single thread the round trip costs about 26 ns more (the
adaptive mutex does not skip its atomics there), and with more loops
than CPUs the spin buys nothing and costs user CPU (64 loops on 32
vCPUs: throughput 1 to 3% lower, user CPU 8 to 12% higher).  Below
saturation CPU per hop falls 7 to 10%.  Other libcs keep the default
mutex: FreeBSD's adaptive mutex spins twenty times longer and lost 16
to 22% under oversubscription.

`bench/PERF_GATE.md` now says how to tell a code-layout artefact from a
code regression (L1i misses per thousand instructions, the per-set miss
histogram, and a padding sweep).

---
## CHANGED (2.7): io_uring sends large cached reads to io-wq when the ring is busy

On io_uring a buffered read of page-cached data completes inside the
submitting thread's `io_uring_enter`: the kernel copies the bytes there.
With many such reads in flight on one loop, the loop thread did every
copy in turn and ran nothing else meanwhile.  On a 32-vCPU x86-64 host
(Linux 6.12, XFS), 32 fibers on one loop each reading 1 MiB of cached
data moved 15 GiB/s, p50 1.9 ms per read, where the blocking pool moved
54 GiB/s, p50 0.22 ms, and a 1 ms timer on that loop fired 1 ms late at
p99.  With one reader io_uring was 6x faster than the pool (0.034
against 0.20 ms), and with a cold cache it was never slower, so the fix
had to keep both.

Since 2.7 a buffered `xtc_aio_pread` of at least 64 KiB is submitted
with `IOSQE_ASYNC`, which hands it to the ring's io-wq workers, when at
least three other reads are in flight on that ring and
`cachestat(2)` reports every page of the range cached.  The same 32
readers now move 56 GiB/s (p50 0.50 ms, the timer 0.26 ms late at p99);
8 readers 48 against 17 before and 34 on the pool; 32 readers of 64 KiB
36 against 13 before and 14 on the pool.  One reader, two or
three readers, reads under 64 KiB, direct reads, and reads of a range
not yet in the page cache are unchanged: each condition is there
because a measurement lost without it.  An uncached buffered read is
already asynchronous inline (the kernel waits for the page without a
thread), and under `IOSQE_ASYNC` it would block one of the ring's 4
io-wq workers on the device: 32 cold 1 MiB reads took 37-40 ms that
way against 6-32 ms inline.

Streaming cold reads can still lose.  `cachestat` counts a page that
readahead is still reading as cached (it is in the page cache, locked
until the device answers), so a sequential reader whose readahead runs
ahead of it is sent to io-wq and waits there for the device.  8
readers each streaming a cold 8 MiB in 64 KiB reads on one loop moved
1.06 GiB/s against 1.27 before, and took 57 ms per 8 MiB against 45
(Linux 6.12, XFS on a network-attached block device, the default
128 KiB readahead).  With 256 KiB reads the same case did not lose
(1.08 against 1.09 GiB/s), nor did 1 MiB reads with 1 MiB of
readahead.  The kernel reports no count of pages whose read has
finished, so a loop that streams cold files in 64 KiB reads should read
in larger chunks.  Each check costs
about 1 us per read (`fcntl` plus `cachestat` over 1 MiB) against a 40 us
copy, and only reads of 64 KiB or more on a busy ring pay it.

Where `cachestat(2)` is missing (Linux before 6.5, or a seccomp filter
that answers ENOSYS) or refused (Linux 6.12.12 and later answer only
for a file the caller could open for writing), reads stay inline, as in
2.6.  The ring's io-wq cap stays at 4 bounded workers: with it the
32-reader case already matches the pool, and a loop that serves only
large reads can raise its own cap with `xtc_loop_set_iowq_workers` (8
workers took the same case to 92-96 GiB/s; 32 workers did worse, 74-78).
An `IOSQE_ASYNC` read IS an io-wq read, so `scripts/uring-gate.sh` shows
those reads as punts; its rows say which workloads have them.
`test_aio /aio/large_cached_reads` checks that the loop thread spends
under half the plain copies' CPU time on 16 large cached reads in
flight; before the change it spent all of it.
## FIXED (2.7.0): a process at its fd limit that was sent a descriptor lost its channel on FreeBSD and illumos

**What it was.**  When a process whose descriptor table is full is sent a
descriptor over an `xtc_xproc` channel, the kernel cannot install it.
Linux reports that as `MSG_CTRUNC` on a successful `recvmsg`, and 2.5
handled it: the one message is lost, the channel is left in step, and
the receiver carries on.  FreeBSD (15.0-RELEASE-p13, 15.1-RELEASE-p3 and
later) and illumos report it as a FAILED `recvmsg`, `EMFILE`, which the
frame reader took for an unexpected socket error.  So a child at its
limit ended as if its parent had died (exit status 240, the channel-gone
code), and a parent at its limit stopped relaying that child's messages.
Measured on a FreeBSD 15.1-RELEASE-p8 VM and on illumos, with the two
fd-limit tests forced on: `/frame_io_survived` reported kind=1 code=240
and `/frame_io_relay` never saw the message sent after the descriptor.

**The fix.**  `EMFILE`, and the `EMSGSIZE` that macOS's source returns in
the same place, now mean what `MSG_CTRUNC` means: that one message is
lost and the reader finishes its header and drains its payload.  The
kernels differ in what the failed call leaves behind.  FreeBSD leaves
every byte queued, so the reader simply reads the header again.  illumos
has already consumed the bytes it was asked for, and the -1 carries no
count, so on illumos the reader takes a frame's first header byte on its
own: a failed call then consumed exactly that byte.  Both tests pass on
the FreeBSD VM and on illumos with `XTC_TEST_FD_LIMIT_PASS=1`, and the
FreeBSD fail-before is the base library on the same kernel.  The tests
still run by default only on Linux, because an unpatched FreeBSD kernel
wedges the receiving process for good (see the next section and
"Keep fd headroom" below).  2.1.x has no descriptor passing, so this is
not an LTS change.

## FIXED (2.7.0): on macOS a socket passed over an `xtc_xproc` channel could arrive empty

**What it was.**  macOS's unix socket garbage collector marks reachable
descriptors starting only from descriptors that are themselves in flight
in a message, and scans a socket's receive queue only once that socket
is marked.  An `xtc_xproc` channel end sits in a descriptor table and is
not in flight, so it is never visited.  A socket passed over it with
`xtc_xproc_send_fd` or `xtc_xproc_parent_send_fd`, whose sender had
already closed its own copy, therefore looked unreachable while it
waited in the receiver's queue, and the collector emptied it: the
receiver got a working descriptor that read end-of-file.  The collector
runs whenever any unix socket on the system is freed, by any process.

The 2.5 entry gave the sender a rule (write only after the receiver has
the socket, or keep the other end open until it has read).  **That rule
was wrong, not just incomplete:** it held only while nothing freed a
unix socket during the pass.  Measured with a plain-socket probe and no
libxtc on macOS 15 (arm64 and x86-64, 900 runs of each case): with an
unrelated socket pair freed while the passed socket was in flight,
writing after the receiver had it delivered 0, and keeping the other end
open delivered 0.  Even without that, the CI runners lost 1 to 4 runs in
50 to whatever else they were doing.  A pipe is never affected (900 of
900).

**The fix.**  On macOS each process sends the channel end it holds over
a private socket pair and leaves that message queued for the channel's
life.  The end is then in flight while still held, which makes it a
root of the collector's mark phase, so the queue on it, and every
socket waiting there, is marked reachable.  The same probe with the
receiving end anchored that way delivered 1789 of 1800, with or without
a socket freed mid-flight (the losses fit the probe's own race: it
anchors after the other process has started); anchoring the passer's
own end instead delivered 0 of 700, so it is the receiving end that
matters, and each
process anchors its own because each end receives in one direction.
`test_xproc /send_fd_socket_early` (a child passes a socket it has
already written into and closed) passed 180 of 180 with the fix and 38
of 180 without it, on macOS arm64 and x86-64 across nine CI jobs;
`/send_fd_to_child_socket_early` (the parent does the same to a child
that has said it is up) passed 20 of 20 with the fix and 12 of 20
without it.

**One case is still open: a socket passed to a child before the child
is up.**  The child anchors its end in `xtc_xproc_child_main`, once its
runtime is up and just before its root function runs.
`xtc_xproc_spawn` and `xtc_xproc_spawn_entry` return before that (the
re-exec'd child is still starting), and a socket the parent passes in
that window and then closes can still arrive empty:
`/send_fd_to_child_socket_at_spawn` delivered 0 of 20 with and without
the fix on macOS; it passes on Linux.  The rule for a
parent on macOS: pass a SOCKET to a child only after the child has
answered, that is once `xtc_xproc_recv_from` has delivered the child's
first message (an `xtc_xproc_parent_send` from its root).  Keeping the
socket's other end open does not help.  A pipe, a file and shared memory
are not affected, and nothing is needed for the child-to-parent
direction.  On macOS that test reports SKIP with this measurement
rather than failing.  Closing the window in the library would need the
child's anchor to exist before the exec, which a fork child of a
threaded process cannot safely build; it is not done.  Apart from that
case, the whole `test_xproc` passes on both macOS architectures.

**What it costs.**  On macOS, one extra descriptor in the parent for
every child and one in each child, counted against `RLIMIT_NOFILE` and
`kern.maxfilesperproc`, and one more descriptor in flight per end
(`net.local.inflight`).  They are released with the channel:
`/anchor_lifetime` ends 40 children three ways and requires the
descriptor count and `net.local.inflight` to come back to where they
started, and they do (10 to 10, 0 to 0).  A process that forks without
`exec` inherits the extra descriptor and so keeps the channel open
until it exits or closes it, which is what the channel end it also
inherits already does: measured, the peer sees end-of-file at the same
moment with and without the anchor.  If the anchor cannot be made, the
library logs it and carries on, and only an early-closed passed socket
is at risk again (`/anchor_refused`).  Linux and FreeBSD collect from
every unix socket, not only from descriptors in flight, and need none of
this, and neither does illumos, so nothing changes there.  2.1.x
has no descriptor passing, so this is not an LTS change.  See
`xtc_xproc(3)`.

## FIXED (2.7.0, 2.1.11): the crash dump survives several threads faulting at once

`xtc_crash_handler_install`'s handler guarded against a fault inside the
dump with one process-wide flag.  When two threads faulted together the
first set it and started writing, and the second found it set and
re-raised with the default action, which killed the process while the
first was still in its backtrace: the dump stopped after its banner, with
no backtrace and no `loops:` or `procs:`.  That is the common case for a
data-parallel kernel, where a bad index or weight faults on every
`xtc_par` worker within microseconds (davros, report 37).  The fault
guard's escalation (`xtc_fault_guard_install`) had the same process-wide
flag, so with the guard installed a second thread's fault skipped the
crash handler altogether.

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

Measured with davros's probe (8 `xtc_par` workers, every one faulting),
20 runs each: a full dump (one banner, the backtrace and `procs:`) in 0
of 20 before and 20 of 20 after, both without and with the fault guard;
one faulting worker gave 20 of 20 before and after.  `test_dump` gained
`/concurrent_faults` (every worker faults, 20 runs without the guard and
20 with it, each must show the whole dump) and `/stalled_dump` (with
stderr blocked, the process must still die by its signal after the
10-second bound, and a `SIGABRT` to the writing thread must end it at
once); both fail before the change.

---
## CHANGED (2.7): `xtc_app_drain_on_signal` works on Windows

Through 2.6 `xtc_app_drain_on_signal` returned `XTC_E_NOSYS` on Windows,
so a Windows server could not turn Ctrl-C or a console close into the
bounded drain POSIX gets from one call: davros kept its own console
handler, an event, and the app on a second thread there, and called
`xtc_app_shutdown` itself (davros, report 36).

2.7 implements the same contract.  A console control handler takes
Ctrl-C, Ctrl-Break, closing the console window and a system shutdown,
and a `signal(SIGTERM)` handler takes the C runtime's `SIGTERM`, which
only `raise()` delivers.  A handler marks the request and sends the
app's watcher proc a one-byte message, and the watcher and the drain
thread are the POSIX ones: `xtc_app_run` returns once
`xtc_app_shutdown(app, drain_ns, force_ns, report)` has run.
`xtc_app_destroy` restores the previous `SIGTERM` handler and disarms the
console handler, which stays installed but passes every event on, as a
removed one would: so destroy never calls `SetConsoleCtrlHandler` while
a handler may be running on the system's thread.  The handlers take the
lock `xtc_app_destroy` takes, so a handler never reads a destroyed app.

Three things differ from POSIX, all from Windows itself:

- A console close (and a system shutdown) ends the process as soon as a
  handler returns, or after the system's timeout, 5 seconds for a close
  (`SPI_GETHUNGAPPTIMEOUT`).  The library's handler therefore never
  returns for those two events: the drain and the program's teardown
  after `xtc_app_run` run while it waits, and the process ends when
  `main` returns or at the timeout.  So for a console close
  `drain_ns + force_ns`, plus that teardown, must fit in about 5
  seconds.  Ctrl-C and Ctrl-Break have no timeout.
- A logoff is not taken: only a service receives one, and a service
  must keep running when a user logs off.
- A service is stopped through the handler it registered with
  `RegisterServiceCtrlHandlerEx`, which the library does not own.
  `raise(SIGTERM)` from that handler (or from any thread) starts the
  drain, so no new function was needed for it.

The C runtime resets `SIGTERM` to the default action before it calls a
handler, so the library re-installs its handler while the app is armed;
otherwise a second `raise(SIGTERM)` would end the process.

`test_app`'s `/drain_on_sigterm` now runs on Windows (it asserted
`XTC_E_NOSYS` before) and raises `SIGTERM` twice from a proc, and the new
`/drain_on_console_ctrl` starts the test binary again with a console of
its own (so the event reaches nobody else) for Ctrl-Break, Ctrl-C and a
console close; each must drain both children, one of them by force.

---
## CHANGED (2.7): the `xtc_par` contended window is on by default on Linux

2.6 added a contended poll window to `xtc_par` and shipped it off,
because it could not tell a shared core from a stray gap well enough
to be free (the 2.6 entry below has the measurement).  2.7 changes its
shape and turns it on.

**Who it affects.**  A pool that sets `spin_ns` longer than the default
(100 us) and runs on Linux, created with `contended_ns` 0, which is
what `XTC_PAR_OPTS_INIT` and every 2.5- or 2.6-sized `xtc_par_opts_t`
already hold.  At the default `spin_ns` the window almost never opens
(a 100 us poll rarely contains the 200 us gap the trigger needs: no
arming in 112 runs, a busy loop on a pool CPU included), so a caller
that never set `spin_ns` sees no difference.  Elsewhere (FreeBSD,
macOS, Windows, illumos) the default stays off, as does a Linux whose
`/proc/thread-self/schedstat` is missing (a kernel without
CONFIG_SCHED_INFO, `/proc` not mounted, a container that hides it):
there the lease has nothing to renew on, and that is never an error.

**How to turn it off.**  `contended_ns = -1`.  A negative value was
documented as "off" in 2.6 and still is; it differs from `spin_ns` and
`spin_contended_ns`, where a negative value means the default, for
that reason.  A positive value is the lease's length.

**What changed.**  Two things, and the measurement chose both.

- The window is per THREAD.  A poller's own two gaps 5 to 50 ms apart
  open its own lease and nobody else's.  The 2.6 window marked the whole
  pool, as the consumer's own pool did, so all eight threads parked
  between dispatches to help the one whose core was shared: about ten
  times the futex sleeps, and a futex wake on seven quiet cores per
  dispatch.  Since `contended_pool` (see "an unpinned `xtc_par` pool
  lost about 4% on a shared core" above), an unpinned pool may ask for
  the pool-wide opening; the per-thread lease is still the default and
  a pinned pool's rule.
- The window is a 50 ms LEASE, renewed by the thread's RUN DELAY.  While
  it is open the thread reads its own run delay (the kernel's count of
  the time it was runnable and not running) at most once per half
  lease, and renews only while that grew by 30% of the elapsed time.  So
  it outlives the contention by at most one lease, and a false opening
  costs one thread 50 ms of short polls instead of every thread a
  second (in a pool that set `contended_pool`, every thread one
  lease).  Run delay and not the gaps renew it, because a short poll
  hides the gaps (renewing on them kept half the gain) and an
  involuntary-switch count with them (it fell from 236 to 10 on one
  hogged thread with the window open), while a woken thread on a shared
  core still waits for its CPU.  The 30% bar is measured: at 10% a busy
  host's 20-50% tail kept leases alive (3 of 50 runs below the
  window-off band), at 40% the shared-core gain began to fall.

Measured and rejected on the way: a rate rule at the opening (3
armings within 1 s), and the kernel's signal as an opening gate (run
delay or involuntary switches read when the trigger arms).  Both still
opened on a train of short bursts or a competitor that came and went,
at up to -20%: those ARE a core lost repeatedly for a while, so no rule
at the opening can tell them from a shared core.  What differs is how
long it lasts, which is what the renewal decides.

### The four conditions the default had to clear

The rule: ON by default only if, at 50 runs per arm in an ABBA block
design and read by distribution, it loses nothing on an idle host and on
a busy one, bounds the cost of a false opening, and keeps the
shared-core gain.  Measured on a 32-vCPU x86-64 host (Linux 6.12), 8
pinned workers, 8 chunks per worker, gaps of 4 us with one in three
drawn from [32, 256] us, `spin_ns` 300 us, against the same pool with
the window off (`bench/bench_par_contended.c`, `bench/stray.c`,
`scripts/par-window-ab.sh`; "2.6" is the 2.6 library with a 1 s window,
the shape it shipped off).

A shared core, a busy loop pinned to one pool CPU (median dispatches
per second against the window off; every 2.7 run was above the
window-off arm's maximum):

| work per dispatch | 2.7 default | 2.6, 1 s |
|---|---|---|
| 20 us | **+15.0%** | -13.6% |
| 100 us | **+45.4%** | +22.0% |
| 200 us | **+60.1%** | +40.7% |

Where the window has nothing to win, at 20 us per dispatch: the mean
against the window off; the runs below the window-off arm's minimum;
the worst run.  *Idle* injects one 2 ms burst per 1.1 s on a pool CPU.
*Busy* runs 40 unpinned threads that each burn and sleep about 10 ms at
a time (`stray busy 40 10 10`), the shape of a shared build host, which
is what armed the 2.6 window on a pool that did not share its cores; it
armed the window-off pool in 6 of its 50 runs.  *Pair*, *10 ms* and
*train* arm the trigger by construction without sharing the core (two
2 ms bursts 10 ms apart, one 10 ms burst, five 2 ms bursts 10 ms apart),
so every lease they open is a false opening:

| condition | 2.7 default | 2.6, 1 s |
|---|---|---|
| idle | +0.1%, 1 of 50, -0.7% | +0.1%, 0 of 50, -0.4% |
| busy | -0.1%, **0 of 50**, -1.9% | -2.6%, 17 of 50, -9.5% |
| pair | -0.1%, 1 of 50, -0.8% | -8.6%, 21 of 50, -24.4% |
| 10 ms | -0.1%, 1 of 50, -0.9% | -8.2%, 21 of 50, -24.7% |
| train | +0.0%, 3 of 50, -1.5% | -19.6%, 50 of 50, -23.4% |

The runs on which a 2.7 lease opened falsely averaged +0.0% against the
window off in each of the three constructed conditions (the worst run
-1.5%), where a 2.6 false opening cost 20 to 21%.  So the 2.6 trigger
alone was not enough, which is why it shipped off, and the lease is
what makes it safe.

On a 32-vCPU aarch64 host (Linux 6.12), 24 runs per arm: +42.6% at
100 us and +52.6% at 200 us on a shared core (2.6: +39.7%, +49.4%),
+13.1% at 20 us, and on the other conditions at most 3 runs below the
window-off minimum, the worst -3.7% (2.6: 14 to 22 of 24 runs below it
on the busy and constructed conditions, the worst -12.8%).

**Its cost.**  Each pool thread keeps one descriptor for its run delay
while the window is on (8 for an 8-thread pool, closed when the thread
exits).  A read is a `pread` of it: about 0.4 us back to back and
0.75 us from a poll, and about 7 us on a thread that was just off its
CPU, which is when a lease OPENS.  It runs only while a lease is open,
at most once per half lease: at most 0.03% of one thread's time.

`xtc_par_stats_t.windows` still counts armings whether or not the
window is on; to size a pool's contention, read it with the window off.

**An unpinned pool.**  Every measurement above is of a pinned pool.  An
unpinned one lost about 4.4% of a decode on a shared core under the
per-thread lease (davros report 43); `contended_pool` is the opt-in for
it (see "an unpinned `xtc_par` pool lost about 4% on a shared core"
above).

## FIXED (2.7.0, 2.1.11): a verifying SChannel client failed every handshake

Since 1.51 an SChannel (Windows) CLIENT verifies the server by default,
as on the other backends, and since then every such client failed every
handshake with `XTC_E_INTERNAL`, against every server.  The backend let
SChannel validate the server's certificate itself
(`SCH_CRED_AUTO_CRED_VALIDATION`), and that validation refuses a
connection made with no target name (`SEC_E_WRONG_PRINCIPAL`), while
the backend passed none: it had no `xtc_tls_set_hostname` until 2.7.
Only a client that turned verification off could connect.

A verifying client now asks SChannel not to validate and checks the
certificate itself once the handshake completes: it builds the chain
against the Windows trust store and applies the SSL policy, which
requires a trusted root, certificates in date, and the server-auth
usage, and that the certificate names the host given to
`xtc_tls_set_hostname`; with no name it checks the chain only, as the
other backends do.  A refused certificate fails the handshake with
`XTC_E_INTERNAL`, and the connection's later reads, writes and
handshakes return the same.

Measured on Windows Server 2025 against public HTTPS servers: with no
name, a connection to each of four well-known servers failed before and
succeeds after; with the right name it succeeds, and with a wrong name
it is refused, before and after; and an expired certificate, a
certificate for a different host, a self-signed certificate and one from
an untrusted root are refused with and without a name.  Two things
behave as the platform does rather than as OpenSSL does: a server that
leaves out an intermediate certificate still verifies, because the
Windows chain engine fetches the missing one from the address in the
certificate, and a revoked certificate is not refused, because no
backend checks revocation without `crl_file`.

---
## CHANGED (2.7): an SChannel server loads cert_file and key_file, and a client ca_file

Until 2.7 the SChannel backend ignored `cert_file`, `key_file` and
`ca_file`, so an SChannel server had no certificate and could complete
no handshake, and a client with `ca_file` trusted the Windows store
instead.  Its server side had never run, and it had two more defects
that running it found: the first call of a server's handshake did not
wait for the ClientHello, and it passed the client's request flags to
`AcceptSecurityContext`, where the same bits mean other things.

A server now reads `cert_file` (the leaf certificate and any chain after
it) and `key_file`, which must be an unencrypted PKCS#8 key (what
OpenSSL 1.1 and later write; another form is `XTC_E_NOSYS`).  SChannel
signs in a system process, which cannot use a key that lives only in
the caller, so the key is imported into the machine key store under a
random name and deleted when the context is destroyed.  Created by an
administrator on Windows Server 2025, the key's file under
`%ProgramData%\Microsoft\Crypto\Keys` grants SYSTEM and
Administrators full control and no one else, although the directory
lets everyone read; the file a non-administrator creates was not
measured.  NB: a process that dies with a server context alive leaves
that key behind, as that file.  The user key store
would avoid that, but it protects keys with the user's DPAPI secret,
which a logon without a password (ssh with a key, most services) does
not have, and there it stored nothing.  A key that does not match the
certificate is found at the handshake, where OpenSSL finds it at
`xtc_tls_ctx_create`.

A client with `ca_file` trusts only that file's certificates, through a
chain engine whose roots are exactly them.  A server context that asks
to verify clients (`XTC_TLS_VERIFY_REQUEST` or `REQUIRE`) is now
`XTC_E_NOSYS`: the backend never checked client certificates, and
before it accepted any client, silently.

`test/msvc/test_schannel_loopback.c` runs in the MSVC gate (the
default build, with the backend compiled into the driver): a server
from PEM files, clients that trust it through `ca_file`, by name and by
address, and that refuse it with the wrong name, the wrong `ca_file`,
and the system store; 64 KiB each way.  Built against the backend
without these changes it fails every case, and with the name, the
`ca_file` engine, or the policy result taken out of the check it fails
the cases that need each.

SChannel still negotiates only TLS 1.2: the backend asks for its
credential with the legacy `SCHANNEL_CRED`, and TLS 1.3 needs
`SCH_CREDENTIALS`.  A client with `min_version` 1.3 fails
`xtc_tls_ctx_create` with `XTC_E_INTERNAL`.  The m18 suites do not run
on SChannel yet: the MSVC build has no option that links a TLS backend
into its library.

---
## FIXED (2.7.0, 2.1.11): a wolfSSL server with no certificate fails at the handshake, like the others

A SERVER context created without `cert_file` and `key_file` cannot
complete a handshake.  OpenSSL, mbedTLS and GnuTLS create the context and
its connections and fail the handshake with `XTC_E_INTERNAL`, the code
every hard TLS error returns.  wolfSSL refused `xtc_tls_create` instead,
with `XTC_E_NOMEM`, which is the wrong code for a configuration error,
and only in some builds: `wolfSSL_new` refuses a server session with no
certificate unless the library has PSK enabled, which Debian's wolfSSL
(built with `--enable-distro`, which turns on the Qt compatibility layer
and with it PSK) has and a plain `./configure` build does not.  The
wolfSSL backend now makes no wolfSSL session for such a connection, and
its handshake, read, write and shutdown return `XTC_E_INTERNAL`, so all
four backends agree on every build.

Measured on Linux with each backend and with a wolfSSL 5.7.2 built
without PSK: `xtc_tls_create` returned `XTC_E_NOMEM` there before (the
new `test_tls_server /no_cert` fails at that line) and passes after,
and passes on OpenSSL, mbedTLS, GnuTLS and Debian's wolfSSL before and
after.  `test_tls_basic` had allowed `XTC_E_NOMEM` on wolfSSL; it no
longer does.

---
## FIXED (2.7.0, 2.1.11): `xtc_ncpus` costs about 1 us on illumos, not 130

On illumos `xtc_ncpus` and `xtc_topology` found the usable CPUs by asking
the kernel about every CPU id up to `_SC_CPUID_MAX` (256 on a 20-CPU
host): `p_online` for whether it is online and `pset_assign` for its
processor set, two system calls per id, about 130 us a call.  The answer
is the calling thread's CPU partition, which `pset_info(PS_MYID)` returns
in one call: the CPUs of the set the thread is bound to, or of the
default partition when it is bound to none, without the offline ones,
which the kernel takes out of the list.  `xtc_ncpus` is now that one
call, about 1 us; `xtc_topology` sorts the list by id.

Measured on a 20-CPU illumos host in six states, against what
`processor_bind` accepts over every id: no set; a CPU offline; a foreign
set besides; bound into the set; bound into a set with a CPU offline in
it; and unbound with two CPUs offline and a foreign set.  The old and new
code report the same CPUs in each, and `test_cpu` (count equals list,
every listed CPU pins) passes in each.  Nothing is cached, so a CPU going
offline or a set binding made at run time shows at the next call, as
before.

---
## FIXED (2.7.0, 2.1.11): `--enable-shared` links on illumos

`configure --enable-shared` built `libxtc.a` on illumos and then failed
to link `libxtc.so`, for two reasons.  The link line handed the illumos
link-editor (what gcc drives there) GNU ld's `--version-script`, which it
rejects ("unrecognized option").  And with that removed, the link still
failed under the `-z text` the gcc driver passes: the x86-64 preemption
trampoline called the exported `xtc_yield` with a bare `call`, which the
illumos assembler turns into a PC32 text relocation (Linux's assembler
quietly emits a PLT32 for the same source, so the Linux link never saw
one).

The call now names the PLT (`call xtc_yield@PLT`), which assembles to the
same bytes and relocation on Linux.  A hidden alias of `xtc_yield` would
have bound the call locally as well, but it would also have made the
trampoline the one caller an interposed `xtc_yield` cannot catch, and the
PLT call costs nothing a preemption would notice.  On illumos configure
now links with `-h` and a version 2 mapfile (`-M`), the link-editor's
form of a version script.  A mapfile has no glob, so the build writes it
from `dist/libxtc.map` and the objects' symbols
(`dist/libxtc_mapfile.awk`), and the map stays the one list.  The shared
library exports the same 935 symbols on the same version nodes as the
Linux build (compared name by name).

`test/m0/test_symbols.sh` now uses GNU binutils' `gnm` and `greadelf`
where the system `nm` takes no GNU options and there is no `readelf`, as
on illumos, where its [C8] and [C9] checks of the shared library had
never run.  It passes there now, and `make check` passes with a shared
build.
## FIXED (2.7.0): `xtc_topology` listed a FreeBSD CPU numbered 1024 or above

On FreeBSD `xtc_topology` and `xtc_ncpus` read the process's cpuset
with a buffer that grows until the kernel's whole set fits, so a kernel
built with more than 1024 CPUs (`MAXCPU` above userland's `CPU_SETSIZE`)
and a CPU numbered 1024 or above had that CPU listed and counted.
`xtc_thread_set_cpus` takes a 1024-CPU `cpuset_t` and refuses it, so
`xtc_topology`'s promise that every CPU it lists can be pinned was false
there, and a plan built over the list failed to pin.

Both now stop at CPU 1023, as Linux's `xtc_ncpus` and `xtc_topology`
always have (their mask is a `cpu_set_t` of the same size), so the count
and the list still agree.  Pinning a CPU above 1023 would need sized CPU
sets throughout, for kernels this was never run on.
Shown with a preloaded `cpuset_getaffinity` that reports a usable CPU
2047 (a stock FreeBSD 15.1 kernel cannot): `test_cpu`'s `/topology` and
`/affinity` fail before the change and pass after.

---
## FIXED (2.7.0, 2.1.11): `xtc_fs_mkstemp` is close-on-exec from the moment it exists on macOS

2.6 made every libxtc descriptor close-on-exec, and `xtc_fs_mkstemp`
takes the flag from `mkostemp(tmpl, O_CLOEXEC)`.  macOS's SDK declares no
`mkostemp` under any feature macro (macOS 15, arm64 and x86-64), so
`configure` answers no there, and the fallback called `mkstemp` and then
set `FD_CLOEXEC`: a `fork` + `exec` on another thread between the two
calls inherited the temporary file.  The 2.6 entry below said macOS has
had `mkostemp` since 10.12; its libc exports the symbol, but no header
declares it.

Where the headers have no `mkostemp`, `xtc_fs_mkstemp` now generates the
name itself and opens it `O_CREAT | O_EXCL | O_CLOEXEC`, mode 0600,
retrying with a new name while one exists, with `mkstemp`'s template
rules (at least six trailing `X`s, rewritten in place).  The flag is part
of the open, as with `mkostemp`.  Declaring `mkostemp` ourselves was the
other choice; it depends on an export Apple does not document.

`test_fs /mkstemp_fork_race` forks in a loop on one thread while another
creates temporary files, and fails if any child holds a new descriptor
an exec would keep.  With the fallback compiled on Linux, the old code
leaked into about 5% of the children (366 to 455 of about 7,900, in each
of 5 runs) and the new code into none of about 8,000 in 5 runs.

---
## FIXED (2.7.0): `xtc_aio_preadn` crashed a fiber on macOS x86-64

`xtc_aio_preadn` kept an `xtc_aio_t` and a pool job for each of
`XTC_AIO_PREADN_MAX` (256) requests on the caller's stack on every call,
30 KB whatever the batch size, and a 64 KiB fiber stack only just held it.
On macOS x86-64 that frame faulted on every call (`test_sim_preadn` on
every seed, `test_aio_preadn /short_at_eof`): the compiler probes a large
frame through `___chkstk_darwin`, and Darwin's x86-64 probe on a stack
that is not the thread's own touches a final word about the frame's size
below the last page it probed, so a 30 KB frame reaches about 60 KB below
the stack pointer, into the fiber stack's guard page.  The same probe
explains why a 48 KiB stack passed and a 64 KiB one failed: at 48 KiB the
stray probe lands past the guard, in the next fiber's stack, and reads
it harmlessly.

A batch of up to 8 requests now keeps its bookkeeping on the stack (about
1 KB of frame); a larger one takes a single allocation for the call,
made before anything is submitted and freed when the last request is
done, on the kill path too.  A failed allocation fails the call with
`XTC_E_NOMEM`, having submitted nothing.

The same sweep moved four smaller frames off the stack, each 4 to 8 KB
and reachable from a fiber: the cgroup walk behind `xtc_ncpus`,
`xtc_mem_max` and `xtc_mem_avail` on Linux (8 KB), the program path of
`xtc_osproc_spawn` (4 KB), `xtc_xproc_spawn_entry`'s executable path
(4 KB), and `xtc_fs_watch_wait`'s inotify read buffer (4 KB, now 1 KB).
No library function's frame exceeds 4 KiB now, with gcc or clang at any
optimization level or under ASan, and the build fails if one does
(`-Wframe-larger-than=4096 -Werror` on the library, where the compiler
supports it).

---
## FIXED (2.7.0, 2.1.11): `xtc_osproc_spawn` of a program from a fiber crashed the child on macOS x86-64

A program spawned with `xtc_osproc_spawn` (`argv`, not `fn`) from a proc
died of `SIGBUS` before it ran, on every spawn, so the parent's
`xtc_osproc_wait` reported a signalled child (`test_osproc
/wait_with_mail` failed 8 runs in 8 on both releases).  The fork child
runs on the parent fiber's stack until it execs, and it built the new
program's environment in a 32 KB array on that stack (4096 entries).
On macOS x86-64 the compiler probes a frame that large on entry through
`___chkstk_darwin`, and Darwin's x86-64 probe, on any stack that is not
the thread's own, touches one more word about the frame's size BELOW the
last page it probed: about 61 KB below the stack pointer for this frame,
which on a 64 KiB fiber stack is the stack's guard page.  arm64 macOS
probes correctly and Linux does not probe at all, so only macOS x86-64
saw it.

The parent now allocates the array before the fork (the child still
fills it from its own `environ`, and still allocates nothing), so the
child's frame is a few dozen bytes.  The fork child of the `fn` path, and
of `xtc_xproc_spawn`, was never large.

---
## FIXED (2.7.0, 2.1.11): the floating-point environment is per fiber on macOS x86-64

A fiber's rounding mode, flush-to-zero and denormals-are-zero settings,
and the sticky exception flags it raised, leaked to whichever fiber ran
next on the thread, and the fiber came back with that fiber's modes.  On
macOS x86-64 libxtc ran fibers on `swapcontext` (there was no Mach-O
x86-64 fcontext then), and Darwin's x86-64 `swapcontext`, unlike
glibc's,
keeps neither MXCSR nor the x87 control word: a plain
`getcontext`/`makecontext`/`swapcontext` program with no libxtc shows a
fresh context starting with its resumer's modes.  So
`xtc_preempt_involuntary(3)`'s "per fiber on both substrates" was false
there, and `test_async /C10_fp_env_per_fiber` failed on every release
that ran on it; CI's macOS job ran on arm64 only then, where fibers use
fcontext, which saves FPCR and FPSR.

The ucontext substrate now saves MXCSR and the x87 control word on each
side of every switch on macOS x86-64, and a new fiber starts from its
creator's, as `fctx_x86_64_sysv.S` and glibc's `swapcontext` do.  FreeBSD
and illumos keep both registers in `swapcontext` (measured the same way)
and are unchanged.

---
## CHANGED (2.7): a crash model that keeps any subset of the unsynced sectors

The simulator's crash models lost what was written past a file's last
fsync as a prefix: the write-back model truncated each file to its
fsynced extent, and the sqlxtc DST tiers cut each log segment after its
last frame at or below the durable LSN.  A real device persists
written-but-unsynced data in any order: after a power cut, of the
512-byte sectors written since the last fsync, any subset is on the
medium, each sector whole or not at all, and the rest hold their old
bytes.  A log reader that takes the first bad frame for the end of the
log can drop frames after it that did reach the disk, and none of the
prefix models could show it.

`xtc_sim_io_sector_crash_enable(on, survive_per_1000)` adds that model.
With the write-back model armed, every `xtc_aio_pwrite`,
`xtc_aio_pwritev` and `xtc_fs_pwrite` records the sectors it dirties and
their old bytes (a sector written twice keeps the bytes its last fsync
left), an fsync
through `xtc_aio` or `xtc_fs` drops the record, and
`xtc_sim_io_ns_crash` keeps each recorded sector on a seeded coin and
puts the old bytes of the others back, instead of truncating.  The size
becomes the larger of the fsynced size and the end of the last surviving
sector; a file system that journals the size can also keep a larger
one, which the model does not produce.  It records at most 64 files and
65536 sectors, and past that the crash returns `XTC_E_RANGE`.
`xtc_sim_io_sector_reverted(path, &dirty)` says how many sectors of a
file the crash reverted.  A write or sync made with a raw system call is
not seen; a raw sync can make the model revert bytes a device kept, so a
test that writes some files that way must say which files a violation
involves (the sqlxtc tier does).  `test_sim_sector_crash` checks the
model, and planted bug 220 (a sector written twice reverts to its first
unsynced write) must fail it.  POSIX sim builds only.

## FIXED (2.7.0): sqlxtc lost the later writes of a row written twice in one transaction

This is a data loss in the sqlxtc example engine of v2026.11.29,
v2026.12.02 and v2026.12.03.  v2026.11.23, 2.2.0 and every 2.1.x use the
one-file log, whose recovery keeps the last record, and are not
affected.

A transaction that wrote one row more than once (two UPDATEs of it, an
INSERT and then an UPDATE, an UPDATE and then a DELETE, a DELETE and
then an INSERT of the same rowid) committed the row's last write, and
queries saw that write until the store closed.  The commit logged every
write it had buffered, all under its one commit timestamp, and the open
replayed them in order but installed only the first: an install of a
version no newer than the one held is refused.  So an open by an
affected release, after a clean close or after a crash, brought back
the transaction's FIRST write of the row whenever it replayed that
commit from the log (a commit already flushed into a run file read
right).  `BEGIN`, five `UPDATE a SET v = v + 1 WHERE id = 1`, `COMMIT`
reopened with `v = 1`, a row updated and then deleted in one
transaction came back, and a ledger loaded in 1000-transfer
transactions failed its audit after every reopen.  A row written once in
its transaction, and a single-row autocommit statement, were never
affected.

The loss became permanent once the affected engine flushed after such
an open: the checkpoint proc (each `--checkpoint-mb` of log, 64 MiB by
default, or 65,536 rows in the nursery), `sx_storage_checkpoint`, a
committing statement past the nursery's bound, or a clean close with a
large nursery.  The flush wrote the first write into a run file and
moved the log's flush boundary past the commit, and retention then
deletes that log segment.  From then on the store no longer holds the
transaction's later writes to the row, and no release can bring them
back.  Transactions that read the reverted value and wrote from it (an
increment, a transfer out of a balance) are wrong too, and they are
newer commits, so nothing can tell them apart from correct ones.

2.7.0 logs each row once, its last write, and replays a commit's
records last first, so it also reads the old commits correctly.  A store
in which every affected commit is still past the flush boundary (no
affected open, or an affected open with no flush after it) is repaired
by the first 2.7.0 open.  2.7.0 also rebuilds every index once (index
format 4).  Before that rebuild, if a clean close of an affected release
kept the indexes, it checks them against the rows: they still name the
last write, so a reverted row has an entry missing or an extra stale
one.  For each such index the open logs an ERROR naming the table and
the index, and `sx_storage_index_mismatches()` returns the count.  The
open does not refuse the store: its other rows are good, and you need
it open to see what is left.  The check cannot see a reverted row that
no index covers, or one in a store that crashed after the affected
session, since its indexes were rebuilt from the reverted rows.  A count
of 0 is therefore not proof that nothing was lost.

What to do: for any store that one of v2026.11.29, v2026.12.02 or
v2026.12.03 opened after a transaction wrote a row more than once,
restore it from a backup taken before that release first opened it, or
re-run those transactions.  An ERROR at the first 2.7.0 open names a
table that certainly needs it.

`examples/06_sqlxtc/test_txn_twice` covers the fix, a log in the old
shape, and the check.  It fails on v2026.12.03.  No DST workload wrote a
row twice in one transaction, which is why the simulator missed it.  The
transaction op of `test_sim_sqlxtc_reopen` (and of the four tiers built
on it) now writes each of its two rows twice.  It fails each of seeds 1
to 16 on v2026.12.03, and it catches planted bug 238, which puts the
defect back.

---
## FIXED (2.7.0): a flipped bit in a sqlxtc log frame of zeros drops no acknowledged commit behind it

The sqlxtc example's open ends the newest log segment at the first frame
that does not check only when the frame shows a sector the interrupted
write never reached: some 512-byte file sector whose share of the frame
is all zero.  Otherwise the frame was damaged at rest and the open
refuses the store.  The rule rests on every sector a written frame
reaches holding a non-zero byte, and the frame did not guarantee it, in
two ways:

- a frame whose row holds 512 aligned bytes of zeros (an all-zero BLOB,
  a zero-padded fixed-width value) read as torn however it was damaged.
  Measured over 200-row stores: 81.6% of frames with a 700-1300 byte
  zero BLOB a row, 99.5% with a 1024 or 2048-byte zero-padded record,
  0% for text and integer rows;
- a frame that started in the last 1 to 7 bytes of a sector, with the
  low bytes of its LSN zero, did the same for any row.

So one flipped bit in such a frame, after a crash, ended the log there
and the open served the rows before it, silently dropping every
acknowledged commit after it: a flip 25, 50 or 75% of the way through a
200-commit log of zero-padded rows opened the store with 50, 100 or 151
of the 200 rows.

2.7's log writes a segment of header version 2, whose frames carry the
stamp `0xA5` at every 512th byte counted from the frame's start and end
in the high byte of their checksum tag (`0x43`, the checksum is written
little-endian).  A sector's share of a frame is the frame's start, its
end, or 512 bytes of its middle, and each holds one of those, so an
all-zero share now means "never written".  The reader checks the stamps
as well as the CRC32C: a frame of zeros whose middle sector a torn write
never reached would otherwise check (the missing bytes were zeros
anyway), stay in the log, and carry the old blind spot.  The same flips
are now refused on every row shape measured, and a real torn tail is
still cut.

**A flip in the newest durable frame** was still read as a torn tail in
2.7.0, which dropped that one acknowledged commit, since the rule above
needs a frame after the damaged one to tell the two apart.  Fixed on
main, with damage to two adjacent frames and a zeroed block: see the
entry at the top.  Version 1 logs, and every release before 2.7, have
the same limit or a wider one.

The cost is one byte per frame plus one per 511 bytes (0.8%
of the log at 100-byte bodies, 0.26% at 2 KiB), with commit throughput
within the run-to-run spread.

Logs from earlier builds open: a version 1 segment is read frame for
frame, and the open starts a new version 2 segment before the first
commit, so the old limit stays confined to frames an older build wrote.
The engine starts that segment only once the page file no longer says
"clean": a first open of a cleanly closed v2026.11.29 to v2026.12.03
store that died between the two would otherwise leave a log that ends
past the clean close's recorded end, and every later open refused the
store as missing segments (found by review before release, never
shipped).
A build before 2.7 refuses a version 2 segment as damaged (`no valid
segment header`) rather than misread it.  test_clean_restart (zeroblob
flips), test_wal_seg (a version 1 segment reopened, appended to and
read back) and the DST tier test_sim_wal_stamp (a torn zero frame is a
tear, a flipped bit in one is damage, over version 1 and 2 segments,
with planted bugs 224-227) guard it.  The one-file log of the legacy
recovery path keeps the plain frame.  Not for 2.1.x: the LTS sqlxtc has
the one-file log, whose open ends at the first bad frame for every row.

## FIXED (2.6.0, 2.1.10): `xtc_ncpus` and `xtc_topology` honour a FreeBSD cpuset and an illumos processor set

On Linux both count only the CPUs the caller may actually run on
(`sched_getaffinity`), but on FreeBSD and illumos they reported every
ONLINE CPU: `sysconf(_SC_NPROCESSORS_ONLN)` for the count, and for the
list either CPUs numbered 0..n-1 (FreeBSD, so both the count AND the
identities were wrong) or every `cpu_info` kstat (illumos).  A process
in a cpuset then planned threads onto CPUs it may not use, and
`xtc_thread_set_cpus` rightly refused them, so `xtc_par_create` with
those `cpus` failed.  davros's `--engines N` plan did exactly that: in
`cpuset -c -l 1,3,5,7` it named CPUs 0 and 4 and the server did not start
(davros, report 35).

2.6 intersects both with the platform's restriction.  On FreeBSD that is
`cpuset_getaffinity(CPU_LEVEL_WHICH, CPU_WHICH_PID, -1)`, and the LEVEL
matters: measured on FreeBSD 15.1 against what the kernel accepts for a
pin, under `cpuset -c -l 1,3,5,7` (a process cpuset) `CPU_LEVEL_CPUSET`
and `CPU_LEVEL_WHICH` both report {1,3,5,7}, but under a plain `cpuset -l
1,3,5,7` (a thread mask, which the kernel re-expands inside the
process's set, so a pin outside it still succeeds) `CPU_LEVEL_CPUSET`
reports all 8 and `CPU_LEVEL_WHICH` reports 4.  Reporting 4 matches
Linux, where `sched_getaffinity` under `taskset` reports the 4 of the
thread mask while a `sched_setaffinity` outside it also succeeds: both
platforms describe where the caller's threads WILL run, not the widest
set the kernel would tolerate.

illumos had the same defect and one more direction of it, which report 35
only guessed at.  A CPU is usable there when its processor set is the one
the process is in, so BOTH of these were wrong: a process bound into a
set (`psrset -e`) saw every CPU on the machine, and a process in NO set
saw CPUs that belong to someone else's set, which it may not use either.
Measured on illumos over every CPU against what `processor_bind` accepts,
in both states: the `pset_bind(PS_QUERY)` / `pset_assign(PS_QUERY)`
equality predicate the fix uses matches the kernel exactly, 0 mismatches
of 28 CPU ids each way (20 online, 2 of them in a foreign set).

`test_cpu` grew the invariant that actually matters to a caller, on every
platform rather than per-platform: every CPU `xtc_topology` reports must
be one `xtc_thread_set_cpus` accepts, and `xtc_ncpus` must equal the
list's length.  The restriction can come from a cpuset, a taskset, a
processor set or a jail, and no single test host can arrange them all, so
the assertion is unconditional and whichever host runs under a
restriction exercises it.  Verified failing before the change and passing
after on FreeBSD under `cpuset -c -l 1,3,5,7` and on illumos under
`psrset -e`.

---
## FIXED (2.6.0, 2.1.10): a fault on a compute-pool thread writes its crash dump

libxtc creates every thread of its own with all signals blocked
(`__os_pthread_create_masked`), which is right for process-directed
signals: a `SIGCHLD` or a `SIGTERM` must land on the embedder's chosen
thread, not on a scheduler.  But a SYNCHRONOUS fault whose signal is
blocked is force-delivered with the DEFAULT action, so on a thread that
never unblocked them a `SIGSEGV` killed the process outright:
`xtc_crash_handler_install`'s handler never ran, and no "xtc fatal
signal" dump or backtrace was written.  The loop threads have opened
them since 2.2 (`__coro_open_sync_signals`, added because a contained
fault on an `xtc_exec` worker killed the process instead of the proc),
but `xtc_par`'s workers and the blocking pool's workers never did
(davros, report 34).  That is where davros's faults happen: it moved its
SIMD pool onto `xtc_par` and its GPU step waits onto the blocking pool,
so most of a forward pass's kernel work runs on `n - 1` of `n` pool
threads, and a bad weight, a crafted file the loader missed, an
out-of-range index or a driver fault during a GPU wait all land there.

2.6 opens `SIGSEGV`, `SIGBUS`, `SIGFPE`, `SIGILL` and `SIGABRT` at the
top of both worker bodies, through one internal helper
(`__os_thread_open_fault_signals`) the loop threads now use as well, so
the set cannot drift between them.  **The fault is still not contained**:
containment is a proc construct (`xtc_fault_guard_install` turns a fault
on a proc's fiber into that proc's death) and a pool thread carries no
proc even when the dispatching fiber is one, so the guard has nothing to
unwind and makes no difference there, armed or not.  What changes is that
the dump gets written before the process dies.  `xtc_par(3)`,
`xtc_blocking(3)` and both headers say so.

The pools do NOT open the preemption signal (`SIGVTALRM`), and that is
deliberate: its handler redirects the interrupted FIBER's context, and a
pool thread runs no fiber, so a tick delivered there has nothing to
redirect.  Measured rather than assumed: with the signal left blocked by
the worker's own mask, a worker that calls `xtc_preempt_arm` for itself
still gets `XTC_OK` and 59 ticks over 60 ms of CPU, because
`xtc_preempt_arm` unblocks the signal on the arming thread as its own
step.  So a thread that explicitly asks for preemption still gets it, and
one that does not is not interrupted.

The other threads libxtc creates were checked for the same gap, and the
ones left blocked are left blocked for a stated reason:

| thread | runs caller code? | fault signals |
|---|---|---|
| `xtc_exec` loop workers | yes (every fiber) | already open since 2.2 |
| `xtc_par` workers | yes (`fn`) | OPENED here |
| blocking-pool workers | yes (`fn`) | OPENED here |
| RCU reclaimer (`rcu.c`) | yes: it calls the retiring caller's `xtc_rcu_free_fn` | OPENED here |
| lock-manager deadlock detector | yes: in the DEFAULT detect mode (`XTC_LOCK_DETECT_PERIODIC`) this thread is itself the caller of `xtc_lockmgr_check_deadlocks`, so a consumer's `victim_pick_fn` runs here | OPENED here |
| slab PSI listener | yes: it calls the caller's pressure `fn` after a reap | OPENED here |
| `xtc_app` signal drainer | no: runs `xtc_app_shutdown`, library code only | left blocked |
| `xtc_xproc` parent-gone watcher | no: polls `getppid` and `_Exit`s | left blocked |
| kqueue preempt timer helper (macOS) | no: `kevent` plus `pthread_kill` | left blocked |

The criterion is "does consumer code run on this thread", nothing
narrower: a thread that can reach a caller's callback opens the signals
whether or not any one consumer takes that path today.

`test_dump`'s `/pool_thread_crash_handler` case forks a child that faults
inside an `xtc_par` fn, one that faults inside an
`xtc_blocking_run_off_loop` fn, and one that faults inside a
`victim_pick_fn` the lock manager's detector calls, and requires the dump
in each child's stderr; each fails without its fix (no dump, `strstr`
NULL).

---
## CHANGED (2.6, 2.1.10): every file descriptor libxtc returns is close-on-exec

A descriptor from `xtc_fs_open`, `xtc_fs_mkstemp`, `xtc_aio_open` or
`xtc_bdev_open` had no `FD_CLOEXEC`, so a child spawned while one was
open inherited it (davros, report 32).  Sockets have carried the flag
since 0.1 and 2.4 made Windows sockets non-inheritable (report 25.1), so
files were the one kind of libxtc descriptor that leaked across an exec.
davros spawns `curl` from its update check while its request procs, its
config writer, its KV store and its expert-stream cache all hold libxtc
file descriptors; each one was open in `curl` for the length of the
check, which kept a deleted KV checkpoint's blocks allocated until `curl`
exited and gave whatever `curl` is on the PATH a read or write descriptor
it should not have.

2.6 opens every one of them close-on-exec.  On POSIX the flag is part of
the open: `O_CLOEXEC` in `__xtc_fs_oflags`, which `xtc_fs_open`, the
`xtc_aio` namespace offload and `IORING_OP_OPENAT` all use, plus
`mkostemp(tmpl, O_CLOEXEC)` for `xtc_fs_mkstemp` and `O_CLOEXEC` on
`xtc_fs_sync_dir`'s directory and `xtc_bdev_open`'s device.  On Windows
the `CreateFile` handle `xtc_fs_open` wraps was already non-inheritable
(no `SECURITY_ATTRIBUTES` means `bInheritHandle` FALSE), so
`xtc_bdev_open` was the one leak there: it goes through the CRT's
`_open`, whose handle IS inheritable, and it now passes `_O_NOINHERIT`.
The `mkstemp` shim in `compat/unistd.h` takes the flag too, though no
libxtc descriptor-handing path uses it (`xtc_fs_mkstemp` on Windows is
`_mktemp_s` plus `xtc_fs_open`; the shim serves `dump.c` and the MSVC
test drivers).  `mkostemp` is declared
under the feature macros `xtc_int.h` sets on every platform measured here
-- glibc 2.40, musl, FreeBSD 15.1 and illumos -- so none of them takes
the fallback that sets the flag after the open; `configure` and `meson`
probe for it rather than assume, both because it is not in POSIX and
because macOS is a supported target with no host here to measure.  On
macOS that fallback left a window, closed in 2.7 (FIXED (2.7.0, 2.1.11)
above).

**THIS IS A BEHAVIOUR CHANGE.**  A program that relied on a child
inheriting a descriptor from one of these calls now finds it closed in
the child (its reads fail `EBADF`).  There is no flag to opt out, because
a flag means every caller has to remember it, which is how davros's own
`open(2)` calls ended up carrying `O_CLOEXEC` by hand.  A caller that
wants a child to inherit a descriptor clears the flag itself after the
open:  `fcntl(fd, F_SETFD, fcntl(fd, F_GETFD) & ~FD_CLOEXEC)`, or
`SetHandleInformation(h, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT)` on
Windows.

`test_fs`'s `/cloexec` case asserts the flag on each kind of descriptor,
and a probe that re-execs itself with the descriptors open shows a child
inheriting four of them before the change and none after.  Measured on
Linux (glibc and musl), FreeBSD, illumos and Windows.

---
## Upstream: bugs in other projects that libxtc users can hit

Each entry here is a defect in an operating system, a compiler runtime
or a library that libxtc depends on, and not in libxtc.  Each says what
a libxtc user sees, what was measured, what libxtc does about it, what
you do, and where the fix is.

### FreeBSD 15.0 and 15.1: a process at its fd limit sent a descriptor wedges in the kernel

**Affects** FreeBSD 15.0 before 15.0-RELEASE-p13 and 15.1 before
15.1-RELEASE-p3.  **Symptom:** a process whose descriptor table is full
and that is sent a descriptor over a unix socket (an `xtc_xproc` channel
is one) hangs in `recvmsg` for good: one thread spins in `soreceive` in
R state, `SIGKILL` stays pending, and only a reboot ends the process.
**Evidence:** seen on a 15.1-RELEASE-p2 host (88 minutes in R state,
SIGKILL never acted on), and reproduced on a 15.1-RELEASE-p8 VM with
the upstream fix reverted.  A profile of the stuck thread puts every
sample in the receive path's socket buffer recount loop, which the
failed descriptor install had left circular, with the buffer's lock held.
**libxtc cannot work around it:** it happens inside the kernel call,
before any library code runs.  **What you do:** update the base system
(`pkg upgrade -r FreeBSD-base` or `freebsd-update`, then reboot), and
keep descriptor headroom in any process that receives descriptors (see
the 2.5 entry on descriptors traveling with `xtc_xproc` messages).
**Upstream status:** fixed by FreeBSD-SA-26:57.unix
(CVE-2026-58090): releng/15.1 commit 0e4c26a82cb1, releng/15.0
21de91422ca2, stable/15 06833c3e9813.  The advisory describes a
use-after-free in the same code and does not mention the hang.  On a
fixed kernel the same `recvmsg` fails with `EMFILE`, which libxtc 2.7
handles (the FIXED (2.7.0) entry above).  A related problem remains on
current kernels and main: a `recvmsg` with `MSG_WAITALL` that copies data
and then reaches a descriptor it cannot install returns -1 and loses
the copied bytes.  libxtc never passes `MSG_WAITALL`, so it is not
affected.  Not yet reported upstream.

### macOS: a socket passed while its sender has closed it can lose its data

**Affects** macOS 15 (measured, x86-64 and arm64); the code involved is
the same in the macOS 26 kernel sources.  **Symptom:** a process passes
one end of a socket pair with `SCM_RIGHTS`, writes into the other end and
closes it; the receiver takes the descriptor and reads end-of-file.
Linux and FreeBSD deliver the bytes.  A pipe, a file and shared memory
are not affected.  **Cause (from the kernel source, confirmed by
measurement):** the unix socket garbage collector starts from
descriptors that are themselves in flight, so a socket that sits only in
a message queued on the receiver's channel looks unreachable once the
sender closes its copy, and the collector empties it.  It runs whenever
any unix socket on the system is freed.  **What libxtc does:** since 2.7
it keeps each `xtc_xproc` channel end in flight on a private socket pair,
which makes the collector reach the queue (the FIXED (2.7.0) entry on the
macOS socket collector).  **What you do:** over `xtc_xproc` on 2.7 or
later, pass a socket to a child only after the child has sent its first
message; child to parent needs nothing.  Over a unix socket of your own, the
receiving end needs the same treatment: send it over a socket pair you
keep and leave the message queued; writing after the receiver has the
socket, or keeping its other end open, does not avoid the loss.
**Upstream status:** not yet reported to Apple.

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
stack pointer (7 pages plus the frame), on the final probe
instruction; 48 KiB stacks happened to land the probe in the
neighbouring fiber's stack rather than the guard page, and 80 KiB stacks
have the room.  **What libxtc does:** the two library frames that hit it
(`xtc_aio_preadn`, about 30 KB, and the fork child's exec preparation,
about 32 KB) are being made small, so no library frame on a fiber path
is large enough for the over-probe to reach the guard page.  **What you do:** on macOS x86-64,
keep any frame of 4 KiB or more off a fiber (put large buffers on the
heap or in the proc's own allocation), or give the fiber a stack with
at least twice that frame's size free below the call.  **Upstream
status:** not yet reported upstream.

### LLVM AddressSanitizer: stale poison on a fiber stack after a recovered fault

**Affects** libxtc 2.1.x built with `-fsanitize=address` (clang or gcc)
when the application arms its own `xtc_proc_recovery_arm()`; libxtc
2.4 and later are not affected.  **Symptom:** after a contained fault,
ASan reports a `stack-buffer-overflow` on a local variable that was
never overflowed.  On FreeBSD the runtime also prints "ASan is ignoring
requested __asan_handle_no_return".  **Cause:** the fault's
`siglongjmp` skips frames whose redzone poison is then never cleared.
ASan's `siglongjmp` interceptor calls `__asan_handle_no_return()`, which
clears only the signal stack and the thread's own stack, not the
mmap'd stack a fiber runs on, and it refuses any stack over 64 MiB
(FreeBSD's default thread stack is 512 MiB).  Measured: 133 poisoned
bytes left in a 400-byte skipped window, on Linux and FreeBSD.
**What libxtc does:** 2.4 and later clear the skipped window
themselves with `__asan_unpoison_memory_region`, from the landing hook
that `xtc_proc_recovery_arm()` calls (the FIXED (2.4.0) entry on ASan's
poison).  2.1.x cannot, because the fix needs a new exported symbol.
**What you do on 2.1.x:** call `__asan_unpoison_memory_region` over
the locals your recovered branch reads, under
`#if defined(__SANITIZE_ADDRESS__)`, or move to 2.4 or later.
**Upstream status:** a limit of the runtime rather than a reported
bug.  libxtc tells it each fiber's bounds through
`__sanitizer_start_switch_fiber` on every switch, but on the
`siglongjmp` path, which runs on the signal stack, the runtime asks the
operating system for the thread's stack instead and never looks at the
fiber's.  The warning's own text points at
https://github.com/google/sanitizers/issues/189 (swapcontext support,
closed in 2018), and the request to silence it is
https://github.com/google/sanitizers/issues/980 (open since 2018).

### OpenSSL 3.2 to 3.4: LeakSanitizer reports leaks when kernel TLS is declined

**Affects** OpenSSL 3.2.0 to 3.2.4, 3.3.0 to 3.3.3, and 3.4.0 to 3.4.1
(the code is not in 3.1 and earlier).  **Symptom:** a libxtc program that calls
`xtc_tls_enable_ktls` before a TLS 1.3 handshake, on a host where the
kernel declines kernel TLS (no `tls` module loaded, or a cipher the
kernel cannot do), fails under LeakSanitizer with about 9 KiB leaked in
14 allocations, every frame inside libssl and libcrypto (`BIO_new_ex`
from `ssl_set_new_record_layer` from `tls13_change_cipher_state`, and
`ssl_init_wbio_buffer`).  `test_tls_ktls /roundtrip` and `/declined` show
it.  **Evidence:** one ASan build of `test_tls_ktls` run against each
library: OpenSSL 3.3.3 and 3.4.1 leak, 3.4.3 and 3.5.9 do not.  Without
a sanitizer nothing is visible; the leak is per connection that asked
for kernel TLS and was declined.  **libxtc cannot work around it:**
OpenSSL's kernel-TLS record layer frees its failed state with the wrong
call, inside the handshake.  **What you do:** use OpenSSL 3.2.5, 3.3.4,
3.4.2, 3.5.0 or later; or do not call `xtc_tls_enable_ktls` where the
kernel cannot take the connection.  **Upstream status:** fixed by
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

## CHANGED (2.5): a file descriptor can travel with an `xtc_xproc` message

The `xtc_xproc` channel carried bytes only, so a consumer that runs part
of itself in a child process could not hand the child anything the kernel
names by descriptor (davros, report 27).  Two things it wanted to:  the
per-step GPU fence its modules return, which its in-process path parks on
with `xtc_accel_wait_fence`, and the shared memory holding each step's
rows.  Without fd passing it gave up CPU/GPU overlap in its isolated mode
(5 to 9% of serving throughput, measured) and had to name every shared
buffer in `/dev/shm`, which leaves an object behind when the server is
killed between creating one and the child opening it.

2.5 adds `xtc_xproc_send_fd` and `xtc_xproc_parent_send_fd`: one
descriptor alongside a message, `len` may be 0 (a descriptor on its own),
capped at `XTC_XPROC_MSG_MAX` as the plain calls are.  The caller keeps
its descriptor; the receiver gets a duplicate of its own, close-on-exec
on POSIX and non-inheritable on Windows.  POSIX passes it in `SCM_RIGHTS`
ancillary data on the channel's socketpair; Windows duplicates it
directly between the process tables through the child process handle the
parent already holds (`DuplicateHandle`, or `WSADuplicateSocketW` plus
`WSASocketW` for a socket, which is the documented path and the only one
that works for a layered provider).

**Ownership is explicit, and it is the one thing to read before using
these.**  The descriptor arrives with its message in the new
`xtc_msg_info_t.fd`, and the receiver owns it ONLY if it took the message
through `xtc_recv_match_ex` with an `out_info` whose size covers that
field.  Taken any other way -- `xtc_recv`, `xtc_recv_match`, an
`out_info` sized as 2.4's struct was -- or freed unread because the
receiver died or its mailbox was torn down, the library closes it.  So
code that knows nothing about descriptors leaks none, and a receiver that
wants one asks for it.  The field is -1 on every other message, and -1
inside an `xtc_match_ex_fn` predicate even for a message that carries
one, because a predicate may decline the message and so never owns the
descriptor.

Two caveats.  A message carrying a descriptor is offered to the mailbox
ONCE rather than waiting for room, because waiting retries by re-sending
the payload and an ancillary descriptor cannot be re-sent: a full mailbox
refuses it and the library closes the descriptor, where a plain message
would have blocked the relay and pushed back on the sender.  THE LOSS IS
CONFINED TO THAT MESSAGE: a refusal is back-pressure from a live
receiver, so the relay stays armed and every later message from that
child arrives as usual.  The first cut retired the relay on any failed
delivery, which was right when a failure could only mean a dead receiver
and wrong once a refusal became routine -- measured on the review's
probe, one refused descriptor then lost all 20 following plain messages,
silently, with the child's `xtc_xproc_parent_send` still returning
`XTC_OK`.  And on macOS there is no `MSG_CMSG_CLOEXEC`, so the
close-on-exec is set with `fcntl` immediately after the `recvmsg`; a
`fork` by another thread in that window would inherit the descriptor.
Both are stated in `xtc_xproc(3)`.

A frame the RECEIVER could not take costs that frame and nothing more
either.  `MSG_CTRUNC` -- which is how Linux reports a descriptor it could
not install, and so what a process at `RLIMIT_NOFILE` sees -- and a
payload allocation failure both lose their message and leave the channel
in step: the reader drains the frame's payload before reporting, since
the kernel delivers the header and leaves the rest queued, so a caller
that reads on is not parsing the payload as the next header.  The child's
pump used to end the CHILD PROCESS for these and report that its parent
had died, while the parent was alive and holding the other end; measured,
a child at its fd limit sent one descriptor reported "exited 4".  Only
end-of-channel, a peer out of step (a length past `XTC_XPROC_MSG_MAX`, or
a frame that cannot be drained) and an unrecoverable socket error end a
child now.  Both lost-frame cases are logged, since neither end sees an
error otherwise.

**Keep fd headroom in any process that receives descriptors.** Sending a
descriptor to a process whose fd table is FULL loses that message on
every platform, and on an unpatched FreeBSD kernel it does worse.  How
the kernel reports it differs: Linux returns the bytes with `MSG_CTRUNC`,
while FreeBSD (15.0-RELEASE-p13, 15.1-RELEASE-p3 and later) and illumos
fail the `recvmsg` with `EMFILE`, and macOS's source fails it with
`EMSGSIZE` or `EMFILE`.  The reader treats all of them as the lost frame the paragraph above
describes, and the receiver carries on.  It did not before 2.7: on
FreeBSD and illumos it took `EMFILE` for a broken channel, so a child at
its limit that was sent a descriptor ended as if its parent had died, and
a parent at its limit stopped relaying the child's messages (measured on
a FreeBSD 15.1-RELEASE-p8 VM and on illumos).  On FreeBSD 15.0 before
-p13 and 15.1 before -p3 the receiving process WEDGES IN THE KERNEL: one
thread spins in `soreceive` with a socket buffer lock held, and
`SIGKILL` is never acted on, so only a reboot ends it.  That is the bug
FreeBSD-SA-26:57.unix fixed: measured on 15.1-RELEASE-p2, and again on a
15.1-RELEASE-p8 kernel built with that fix reverted.  Update the base
system (`pkg upgrade -r FreeBSD-base` or `freebsd-update`, then reboot).
The headroom rule stands on every platform, since a descriptor that
arrives at a full table is lost either way.  The tests that provoke the
condition (`/frame_io_survived`, `/frame_io_relay`) run by default only
on Linux, since a test cannot tell a fixed FreeBSD kernel from an
affected one and a wrong guess leaves an unkillable process behind.
`XTC_TEST_FD_LIMIT_PASS=1` runs them anywhere; they pass on FreeBSD
15.1-RELEASE-p8 and on illumos.

**On macOS, a passed socket's data could be lost; 2.7 fixes it.**  On
macOS a socket passed over the channel whose sender closed its copy
before the receiver took it could arrive empty, reading end-of-file.
This entry used to give the sender a rule: write only after the receiver
has the descriptor, or keep the other end open until it has read.  That
rule was wrong.  It held only while no unix socket anywhere on the
system was freed during the pass, and with one freed, both deliver 0 of
50 (measured on macOS 15, arm64 and x86-64, with no libxtc involved).
See the FIXED (2.7.0) entry on the macOS socket collector for the cause
and the fix; on 2.7 the sender needs no rule.

On Windows a receiver that takes ownership must also know WHICH kind of
descriptor it has, because a socket needs `closesocket` and a handle
`CloseHandle`, and `xtc_msg_info_t` carries no field saying so.  Derive
it with `getsockopt(SO_TYPE)`, as the library's own send path does;
`xtc_xproc(3)` has the snippet.  POSIX needs none of this.

On Windows the value in `xtc_msg_info_t.fd` is a `SOCKET` or a `HANDLE`
cast to `int`, the same cast the rest of the library uses, and NOT a CRT
file descriptor: convert with `_get_osfhandle` before sending and
`_open_osfhandle` after receiving if a CRT fd is what you hold or want.

## FIXED (2.5.0): `--with-tls=libressl` had not compiled since 1.30

The LibreSSL backend did not BUILD for four releases, and
docs/tls.md called it verified the whole time.  `configure` accepts
`--with-tls=libressl` by name, no CI job built it, and nobody tried: so
the matrix row claiming "re-verified against LibreSSL 4.2.1, 5/5 + 2/2"
could not have been produced by any build of 1.30 through 2.4.

Three separate places chose an OpenSSL-3-only API with a guard that
asked "is this BoringSSL?" instead of "does this API exist?".  LibreSSL
is neither OpenSSL 3 nor BoringSSL: it defines
`LIBRESSL_VERSION_NUMBER`, leaves `OPENSSL_IS_BORINGSSL` undefined, and
provides neither API, so each guard chose the arm it cannot compile.

* `src/os/os_crypto.c`, from 1.30 (the release that added HKDF): the
  `EVP_KDF` / `OSSL_PARAM` provider arm, including
  `<openssl/core_names.h>`.  LibreSSL ships `<kdf.h>` with no `EVP_KDF`
  in it and no `core_names.h` at all; removing only the include leaves
  22 distinct errors.  HKDF now selects on `XTC_CRYPTO_HAVE_EVP_KDF`,
  and the other arm needed no change, because LibreSSL ships the same
  one-shot `HKDF` / `HKDF_extract` / `HKDF_expand` from
  `<openssl/hkdf.h>` that BoringSSL does, with identical signatures.
  SHA-3 and ChaCha20-Poly1305 stay keyed to `OPENSSL_IS_BORINGSSL`,
  because those gaps really are BoringSSL's.
* `src/io/tls_openssl.c`, from 1.34.0: the ClientHello SNI selector
  (`SSL_CTX_set_client_hello_cb`, `SSL_client_hello_get0_ext`,
  `SSL_CLIENT_HELLO_SUCCESS`), none of which LibreSSL 4.2 has.
  `XTC_TLS_HAVE_CLIENT_HELLO_CB` now excludes it, and
  `xtc_tls_ctx_set_sni_cb` answers `XTC_E_NOSYS` there as it does on
  BoringSSL.  Compiling that commit and its parent against LibreSSL
  pins the regression to it exactly: the parent is clean.
* `src/io/tls_openssl.c` again, new in 2.5: the session-resumption
  ticket-key work added `<core_names.h>` and `<params.h>` under the same
  "not BoringSSL" guard.  Found in review before release; it is the
  instance that prompted the audit which found the other two.  Gated on
  `XTC_TLS_HAVE_TICKET_KEY_EVP_CB`, with LibreSSL taking the
  `XTC_E_NOSYS` from `xtc_tls_ctx_set_ticket_keys` that BoringSSL takes.

Building it then exposed a run-time defect of the same vintage.
`xtc_tls_set_hostname` returned `XTC_E_NOMEM` for every name on
LibreSSL, so a client got no peer-name check at all -- the one failure
mode the hostname test's own comment says must never be tolerated.
`tls_set1_peername` cleared both verify lists before setting one, and
LibreSSL's `X509_VERIFY_PARAM_set1_ip(vp, NULL, 0)` rejects a NULL
address (its internal setter refuses a NULL source, and the function
separately demands an address length of 4 or 16) where OpenSSL returns
success.  Worse than the return value, it sets the parameters'
`poisoned` flag, which `X509_verify_cert` tests first and answers
`X509_V_ERR_INVALID_CALL` for, so the connection could not have
verified anything afterwards even if the caller ignored the error.  The
IP list is now cleared only when a previous call put something in it,
which is equivalent on every backend.

**What 2.5.0 actually ran**, against nixpkgs LibreSSL 4.2.1: the
library builds with no warnings, and `test_tls` 3/3, `test_tls_basic`
12/12, `test_tls_client` 4/4, `test_tls_server` 13/13 with 3 skipped,
`test_tls_resume` 4/4 with 3 skipped, `test_tls_ktls` 1/1 with 3
skipped.  Every skip is a behaviour LibreSSL does not implement, each
measured against the plain library rather than inferred, and listed
with its reason in docs/tls-matrix.md: no TLS 1.3 NewSessionTicket (so
the resumption cases retry at TLS 1.2, which does resume, and skip only
then), no ticket-key callback, no ClientHello callback, no
`X509_get_signature_info`, and no fatal alert written for a rejected
handshake.  Two of those cases previously FAILED on BoringSSL too, for
the same reasons, and now skip there.

The gap that let this live is closed: `tls-backends` in CI gains a
LibreSSL leg that builds the library and runs the m18 suites, so the
next such guard fails a pipeline instead of a user's build.

## FIXED (2.5.0): an `xtc_proc_wake` that landed before the park was lost

`xtc_proc_wake` fired the target's receive waker only while the target
was already parked, and recorded nothing otherwise (davros, report
29.6).  A wake landing between a process's condition check and its park
was therefore dropped, and a foreign thread cannot know which side of
that window it is on, so the call could not be used as a wake-up at
all: a consumer had to send a payload-free message instead and pay a
copy and a mailbox entry per member per event.  The report's probe
measured it as a full 2 s timeout (`XTC_E_AGAIN`) where the same test
with a 1-byte `xtc_send` returned in 0 ms.

2.5 stores a wake the target has not parked for, and the next park
point that arms the receive waker consumes it.  The two such park
points consume it differently, because their conditions differ:

* `xtc_proc_wait_fd` returns at once with the new `XTC_WAIT_WAKE` bit in
  `*out_revents`.  Its condition is an fd plus whatever the waker made
  true, neither of which libxtc can re-check for the caller.
* `xtc_recv` clears it and keeps waiting.  Its condition IS the mailbox,
  and it arms its waker in the same lock hold that found the mailbox
  empty, so a wake seen there was stored before that check and has
  already been answered.  It never returns a message or an error for
  one.

N wakes before one park coalesce into one, so a stored wake costs at
most one spurious return and the "a spurious wake is always safe" rule
still holds.

**A behaviour change for a caller that tested `*out_revents` for zero.**
Through 2.4 an explicit wake set no bit at all, which a caller could not
tell from a readiness it had already consumed; `XTC_WAIT_WAKE` is now
set for a delivered wake as well as a stored one, so a waker gets the
same result whichever side of the race it landed on.  The return-code
rule is unchanged: `XTC_E_AGAIN` still requires `*out_revents ==
XTC_WAIT_TIMEOUT` exactly.

## CHANGED (2.5): releasing a plain mutex when a contained fault interrupts it

Fault containment unwinds the faulting fiber and releases nothing the
process held, so a `pthread_mutex_t` it was holding stayed locked
(davros, report 29.4).  That is worse than the failed request it came
from: the next contender is usually an OS thread rather than a fiber, so
it blocks for good and one contained fault becomes a hung service.  The
recovery registry could already hold an unlock through
`xtc_proc_recovery_track`, but its records also run on a NORMAL exit and
the call that withdraws one after a normal unlock was internal -- only
fds had a public untrack.  So an embedder's choices were a scope per
locked region (a heap allocation and a recovery record for every lock
taken) or a critical section, which turns any fault in the region into a
process abort and discards the containment.

2.5 publishes `xtc_proc_recovery_untrack(fn, arg)`, so the pattern needs
no allocation:

<!-- fragment -->
```c
pthread_mutex_lock(&hub->lock);
xtc_proc_recovery_track(unlock_hub, hub);
/* work the fault might interrupt */
xtc_proc_recovery_untrack(unlock_hub, hub);
pthread_mutex_unlock(&hub->lock);
```

It drops the NEWEST matching record, so nested regions withdraw in the
order they unwind, is O(records held) with a 16-record per-process
registry, and acts on the calling process only.  XTC_OK, XTC_E_NOTFOUND
when no such record is held, XTC_E_INVAL off a process or for a NULL
callback.  The untrack before the normal unlock is not optional: left
tracked, the record runs again at exit and releases a mutex the process
no longer holds.

**Releasing a lock does not undo a half-finished mutation.**  The fault
interrupted the critical section somewhere, and the next reader sees
whatever state that left.  This fits a lock around state a reader can
validate or rebuild; it does not fit a lock held across a multi-step
invariant repair, where letting the fault take the process is the safer
trade.  The same caveat applies to a process killed mid-mutation.

## CHANGED (2.5): a member count and a payload-free wake for a process group

A group's member count needed a do-nothing `xtc_pg_members` visitor,
which the registry then invoked under its own lock once per member
(davros, report 29.3), and waking a group without a message was not
possible at all: a group form of the pre-2.5 `xtc_proc_wake` would have
dropped the wake for every member that had not parked yet (report
29.6).  2.5 adds:

* `xtc_pg_count(reg, group)`: the member count, the same walk with no
  callback.  A group with no members counts 0 rather than reporting an
  error, because `xtc_pg_subscribe` is idempotent and leaves no other
  trace, so a group never subscribed to and one whose members have all
  left are the same state.  (`xtc_reg_count` counts the whole registry,
  not one key.)
* `xtc_pg_wake(reg, group)`: an `xtc_proc_wake` per member, race-free
  now that each one stores.  Returns the number of members it reached,
  which includes a member that had already exited: `xtc_proc_wake`
  reports success for a gone target by design, so the number is
  "members reached", not a promise that that many processes will run.

A member that exits stays in the group, and so stays counted, until
something removes it (`xtc_pg_unsubscribe`, `xtc_reg_drop_pid`, or the
registry reaper for a pid registered with `XTC_REG_MONITOR`) -- the
same caveat `xtc_pg_send` already carries.  A wake carries no
indication of what changed, so members must be able to re-derive that
themselves; when they cannot, send them the change.

## FIXED (2.5.0): an `xtc_xproc` child no longer outlives its dead parent

`xtc_xproc.h` promised that a child "exits when the parent closes the
channel", and the child's pump did stop on the close, but nothing then
ended the root proc or the process.  A root parked in `xtc_recv` with no
deadline -- which is every request/response child -- kept the loop alive,
so when the parent crashed, was `SIGKILL`ed or exited without
`xtc_xproc_destroy`, the child ran on reparented to init, still holding
whatever it held.  The consumer that reported it (davros, report 28) had
a GPU device child that kept the GPU and its memory, so a restarted
server could not get them back, and had worked around it by polling
`getppid()` in the child's own request loop.

Now the pump exits with `XTC_DOWN_KIND_NOCONNECTION` as reason and kind,
and the root is LINKED to it: a root that does not trap exits is killed
by the link, the loop goes idle, and the process exits.  A root that
calls `xtc_proc_trap_exit(1)` receives that exit as a message instead and
may run cleanup -- the hook for releasing a device or a lock in shared
memory -- within a bound of two seconds from the parent's death, after
which the process `_exit`s with status 254 whatever the runtime is doing.

The bound is enforced by a thread the library starts in every child, at
the top of `xtc_xproc_child_main`, before anything can block.  It polls
`getppid()` every 100 ms and, once the parent is gone, waits the two
seconds and then `_Exit`s.  Three details are deliberate.  It runs on a
thread and on the real clock, because the cases it exists for include a
wedged loop, where a timer, an alarm or a fiber would be starved by the
very condition being bounded.  It starts at `child_main` rather than
when the channel closes, because a loop that seizes up BEFORE the parent
dies would never arm anything, which is exactly the orphan to prevent.
And it compares `getppid()` against the value recorded at start-up
rather than against 1: under a PID namespace, or beneath an ancestor
that has claimed `PR_SET_CHILD_SUBREAPER`, a reparented child is given
the subreaper's pid, so a test against 1 would wait for ever.

Status 254 is distinct from every start-up failure code the child can
return, so a process supervisor can tell "my parent died and I
overstayed" from everything else.  All four causes have values of their
own: 240 the control channel ended and the child shut down in order,
241-249 the loop would not start (`240 - XTC_E_*`), 250-253 a re-exec'd
child could not reach its entry, 254 the parent died and the root
outstayed the grace period.  240 is new in the review round: the pump
first stored `XTC_DOWN_KIND_NOCONNECTION` as its exit status, which is a
KIND constant (4) and not a status, so the orderly channel-closed path
reported "exited 4" -- indistinguishable from an application exit code 4,
and reported that way even on the genuine parent-death path.  A parent
that is alive reads the fate from its shadow's DOWN, where this arrives
as kind `XTC_DOWN_KIND_EXIT` with `exit_code` 240; a parent that is dead
reads nothing, and the status is for the supervisor above it.

If the watch thread cannot START (`pthread_create` at the thread limit),
the child logs that and continues rather than failing to start: the
pump's exit on channel close is independent of the thread, so only the
wedged-loop backstop is lost.  The return value used to be discarded, so
that loss was silent.  Note that on the `xtc_xproc_spawn`
(fork-without-exec) path the thread starts in the child of a
multithreaded `fork`, where starting a thread allocates and a parent
thread holding the allocator lock at fork time can deadlock the child;
the exposure is pre-existing on that path (`xtc_loop_create` allocates
there too) and absent from the exec path, and `xtc_xproc(3)` says so.

Between them the pump's exit and that bound cover the two cases a link
cannot reach: a root that traps exits and never returns, and a root
blocked in a C call off the fiber.

A consumer polling `getppid()` can stop.  Nothing else changes: a child
whose root simply returns behaves as it always did.

The first cut of this fix armed the kernel's parent-death signal
(`PR_SET_PDEATHSIG` on Linux, `PROC_PDEATHSIG_CTL` on FreeBSD) as the
backstop, and that is why it is worth recording what is NOT used here.
The kernel delivers that signal the instant the parent dies, which is
before the pump can report and before a trapping root can clean up, and
`SIGKILL` cannot be caught, so there is no arming of it that preserves
the window above: measured, a trapping root got no cleanup at all with it
armed and a full `kind=4` cleanup with it disarmed.  A catchable signal
would land on an arbitrary thread, which the runtime masks, and its
handler would have to hand the event to the loop -- the one mechanism
that cannot be trusted when the loop is wedged.  The watch thread needs
no kernel support, so macOS and illumos, which have no equivalent
primitive, get the same guarantee as Linux and FreeBSD rather than a
documented gap.

## CHANGED (2.5): a supervised child process can be sent work, and dies with its body

Two gaps in `xtc_xproc_child_body`, both reported by a consumer that had
built on it (davros, report 26).

`xtc_xproc_sup_t.forward`, when nonzero, passes every message the body
receives that is not its child's DOWN on to the child process with
`xtc_xproc_send`, in arrival order.  Without it a supervised child
process could be sent nothing at all: the only handle a parent has on one
is the body's pid (by `spec.reg_name`, or the `xtc_app` registry), the
`xtc_xproc_t *` never leaves the body, and the body freed everything but
the drain -- so a device process, a sandboxed worker pool or any
request/response child was unreachable.  The body is the only sender on
that channel, so arrival order is send order.  A forward that fails drops
the message, because the only reason it fails is a child already dying
whose DOWN is on its way; a caller cannot learn that a message reached no
child, since between a death and the restart there is no body to reach,
and the way to follow a restart is `xtc_reg_whereis_wait(reg, name,
old_pid, ...)` with idempotent or re-issued requests.  With `forward`
unset the body behaves exactly as it did in 2.4.

A forwarded message's DESCRIPTOR goes with it, which is what lets the two
features davros asked for in this round combine: `forward` carries the
requests, and a request names a fence or a step buffer by descriptor.
The body sends such a message with `xtc_xproc_send_fd` and then closes
its own copy, the ownership rule applied to the body like any other
receiver.  The first cut forwarded the bytes alone, so the descriptor was
neither passed on nor closed: the child got a request naming an object it
had no handle on, and the parent lost one descriptor per such message for
the life of the body.  A dropped forward takes its descriptor with it.

The body also now registers an exit hook that destroys its child process,
so any end of the body ends the process with it.  Before, the body
destroyed its child only after the child's own DOWN, so an `xtc_exit_pid`
from a watchdog, a contained fault, or `xtc_sup_stop` -- which kills its
children with `xtc_exit_pid` -- left the process running, and the
supervisor's restart started a second one beside it.  The reporter
measured 1, 2 and 2 child processes across a kill and a stop where 1, 1
and 0 were right; it is now 1, 1, 0.  An embedder that wrote its own body
to work around either gap (about 150 lines, in davros's case, plus the
dead-child-to-next-child hand-off that the library's body owns) can go
back to `xtc_xproc_child_body`.

## CHANGED (2.5): a per-loop io-wq cap and a per-loop file-I/O offload choice

davros (report 29.7) read a model file through `xtc_aio_pread` on a
private loop and found the io_uring build slower than the epoll one, with
no way to act on it: the only switch to the blocking pool is
`XTC_AIO_FORCE_OFFLOAD`, which is process-wide and documented as a test
hook, and the io-wq worker cap (`xtc_runtime_set_iowq_workers`) is
process-global and read when a ring is created, so setting it around one
`xtc_loop_create` and putting it back also changes any ring another
thread creates meanwhile.  2.5 adds `xtc_loop_set_aio_offload` /
`_get_aio_offload` and `xtc_loop_set_iowq_workers` /
`_get_iowq_workers`, all per loop, effective immediately, callable from
any thread, and reaching an executor's loops through
`xtc_exec_loop(exec, i)`.

The measurement behind them is in the man page; the short form, on a
32-vCPU x86-64 host with local NVMe (Linux 6.12) across btrfs over
dm-crypt, raw btrfs, ext4 and XFS: the gap is on BUFFERED reads and
only with few rings, because io_uring issues a file read inline on the
submitting thread and punts to io-wq only when it cannot finish it
there.  A buffered read that misses
the page cache sleeps in the block layer in the loop thread's context,
so the loop runs nothing else and the reads behind it are not even
submitted.  One loop, 24 reads of 2.9 MiB in flight, cold: 2269 MiB/s
native against 3392 on the pool.  A direct read is always punted, so it
has no such problem (3341 against 3387, inside the A/A spread), which
means the 2.5 fix that makes `XTC_FS_DIRECT` actually set `O_DIRECT`
already removes davros's headline symptom.  Raising the cap changes
neither case (4 against 64 workers: 3341 against 3338 MiB/s).

The offload choice is NOT automatic, and will not become automatic: the
right engine depends on whether the bytes are in the page cache.  (2.7
asks `cachestat(2)` exactly that, but only to choose between inline and
io-wq for a large read on a busy ring: see its CHANGED entry.)  On the
same fd and size a warm
buffered read is 412k iops native against 10k on the pool (one fiber,
4 KiB), where the pool's thread hop costs more than the whole read.  So
give a cold-read workload its own loop and set the knob there; leave the
loops serving cached reads and sockets alone.  It is per loop rather than
per fd because the value is a property of the workload, and a workload
lives on a loop; an fd is shared between loops and its number is reused.

`xtc_loop_set_iowq_workers` returns `XTC_E_NOSYS` where there is no io-wq
(every backend but io_uring, and a kernel before 5.15) and records the
value anyway, so the getter reads it back.  A cap set while the loop runs
on another thread is recorded and applied by the loop's next ring
rebuild; a running ring is not re-registered behind its owner's back.

## CHANGED (2.5): `xtc_aio_preadn`, n positioned reads in one call

`xtc_aio_pread` submits one op per call and `xtc_aio_preadv` reads
several buffers at ONE offset, so a caller with several reads at several
offsets had to spawn a fiber per read to get them in flight together --
davros does exactly that, 24 to 48 `xtc_proc_spawn`s per layer, each a
fiber stack and an allocation (report 29.8).  2.5 adds
`xtc_aio_preadn(xtc_aio_req_t *reqs, int n)`: n positioned reads issued
together, the calling fiber parked until all of them finish, each
request's own outcome in its own `res` (a byte count, possibly short, or
`XTC_E_SYS(errno)`).  `XTC_AIO_PREADN_MAX` is 256.

It returns `XTC_OK` once every request has completed, including when
some failed, because the results are per request.  The call fails with
`XTC_E_INVAL`, having submitted nothing, for a NULL array, an n outside
[1, `XTC_AIO_PREADN_MAX`], or any request with a `size` that does not
cover `res`, a negative fd, a NULL buf with a non-zero len, or a
negative off: every request is validated before any is submitted, so a
bad one never leaves a partial batch in flight.  On io_uring the batch is
one submit for all n, chunked if the ring cannot take them at once,
still one park; elsewhere (and on a loop told to offload) they are n
blocking-pool jobs queued before the first wait.  Off a loop they run in
turn, as the scalar calls do there.

There is no ordering between the reads, and two requests whose ranges
overlap in one call have no defined outcome.  A kill that arrives while
the batch is in flight is held until every request has completed or been
cancelled, so a frame that has returned from `xtc_aio_preadn` is never
written again.  There is no `xtc_aio_pwriten`: nothing has asked for one,
and writes at several offsets in one park would need their own durability
story.

## CHANGED (2.6): an opt-in contended poll window for `xtc_par`

Superseded in 2.7: the window is per thread, a lease renewed by the
thread's run delay, and on by default on Linux (`## CHANGED (2.7)`
above).  An unpinned pool can ask for this entry's pool-wide opening
again with `contended_pool`, renewed per thread.  What follows is the
2.6 shape and why it shipped off.

`xtc_par`'s poll before a pool thread sleeps was a fixed `spin_ns`, so
one value had to serve two cases that want opposite answers.  A thread
polling on a core another process wants competes with that process for
the core and loses the scheduler's wake credit, so on a shared core a
short poll is faster; on a quiet core the long poll is what catches the
next dispatch without a futex round trip.  A consumer that moved its own
pool onto `xtc_par` measured about 5% slower decode on a shared core as
a result (davros, report 33).

2.6 adds a window that lets the pool switch between the two at run time,
**off by default**.  A caller that knows its cores are shared sets
`opts.contended_ns` to the window's length; 0 or negative (the default,
and what a 2.5-sized `xtc_par_opts_t` gets) leaves every poll at
`spin_ns`, the same poll budget as 2.5.  With it on, a poller that sees
a 200 us gap (`PAR_PREEMPT_NS`) between two clock reads has lost its
core, and when a second such gap lands 5 to 50 ms after it the pool is
marked contended for `contended_ns`; for that long every thread of the
pool, not only the one that saw the gap, polls `opts.spin_contended_ns`
(negative: `spin_ns / 6`; 0: sleep at once).

### Why it is off by default

The trigger cannot tell a shared core from a stray gap well enough for
the window to be free, and the cost of being wrong is the window's whole
length of short polls.

Measured on a 32-vCPU x86-64 host (Linux 6.12), 8 pinned workers, 8 chunks per
worker, gaps of 4 us with one in three drawn from [32, 256] us, `spin_ns`
300 us, in an ABBA block design against the same pool with the window
off (medians, dispatches per second; `bench/bench_par_contended.c`,
`bench/stray.c`, `scripts/par-window-ab.sh`).  The shared columns pin a
busy loop to one pool CPU.  The stray column runs `stray`, which burns
2 ms on one pool CPU every 1.1 s, so every gap it causes is an isolated
one -- exactly what the trigger must not react to:

| window | shared, 100 us | shared, 200 us | an injected stray |
|---|---|---|---|
| 1 s | +23.7% | +38.7% | **-14.6%**, on 19 of 50 runs |
| 100 ms | +17.5% | +22.4% | -2.7%, on 22 of 50 |
| 20 ms | +11.1% | +10.1% | -0.4%, on 20 of 50 |
| one gap, 1 s | +24.4% | +41.5% | -21.0%, on 46 of 50 |

The last row is the trigger as it was first written, which survives as
planted bug 217, so one source builds every policy and the comparison is
the policy alone.  The OFF arm is the control that makes the stray
column attributable: it saw the same stray gaps in 15 of its 50 runs and
lost nothing (13631 against 13631 disp/s).

The rule the default had to clear was: ON only if a shape puts the
stray-fired runs back inside the OFF arm's band AND keeps the gain at
100 and 200 us.  The 20 ms window is the only one whose fired runs land
in the band (18 of 20, against 3 of 19 at 1 s), and it keeps under half
the gain.  A long window keeps all the gain and pays 15% on every run a
stray opens it for.  Neither clears both halves, and on a pool whose
cores are not shared the window has nothing to win and exactly this to
lose, so the default cannot be a bet that every host is contended.

This replaces the ON-by-default window and the quiet column published in
an earlier draft of this item (-0.1 to -0.5%, "no loss anywhere").  That
column was a median, and it hid the tail: review (rv-api) reproduced the
shared-core gain at every size but found that on a verifiably idle host
14% of runs opened a window for nothing and lost 16% each, in a 100-run
ABBA design whose window-off arm saw the same stray gaps and lost
nothing.  Two fixes narrowed the trigger -- a confirming second gap, then
a minimum interval as well as a maximum, since one stray burst is
observed as several gaps -- and both are in the shipped code, but neither
made a long window's quiet tail disappear.  Hence the default.

The 50 us crossover that draft published as +11.6% is +3.2% in the
reviewer's run and about +4% in this one; the honest statement is that
the crossover is between 50 and 100 us, not between 40 and 50.

### Deciding whether to turn it on

`xtc_par_stats_t.windows` is the counter to read, and it counts whether
or not the window is on: the number of times the trigger ARMED, i.e. saw
two gaps close enough together to mean a competitor rather than a stray.
On the host above, a pool sharing one core with a busy process armed
about 24 times a second, against 0.3 on an idle one with the stray
injected.  So a pool can measure its own contention with the window off
and turn it on if the number says so.

It counts armings and not windows opened from a closed state, because a
window merges the armings inside it: counting openings saturates at one
per window's length, which on those same two runs was 0.5 a second
against 0.3 -- no separation at all.  The arming is the event with the
dynamic range.  Read it with the window off to decide whether to turn
the window on: an open window shortens the polls that observe the gaps,
so one workload reports fewer armings with the window on (about 14
times fewer at a 1 s window, measured in review), and counts taken under
different settings do not compare.

`xtc_par_stats_t.preempts` is the trigger's raw input, the gaps a poller
observed, and is NOT a rate of lost cores: a poll sees only the gaps
inside it, so an open window (polling `spin_ns / 6`) observes 28 to 50
times fewer of them than a full `spin_ns` poll on the same workload.
Read it to see the trigger working, not to size the contention.

Below about 50 us of work per dispatch the window has nothing to switch
to even on a shared core: a short poll loses there in both cases (at
20 us a fixed 50 us poll measures -10.9% shared and -31.0% quiet against
a fixed 300 us one).  At the default `spin_ns` (100 us) the window is a
no-op in both directions, since `spin_ns / 6` is already short, so it
matters only to a caller that asked for a long poll.

One thing inside `par_spin` changed to make the signal exist at all.
The clock was read only on the poll's timeout path, and the thread that
loses its core is precisely the one whose next readiness check succeeds
(it comes back to a dispatch published while it was off the CPU), so it
returned before measuring the gap it had just suffered: `preempts` was 0
to 4 per 2000 dispatches where the gaps themselves happened hundreds of
times.  The clock is now read on the way OUT of a poll that lasted
longer than its first batch of 64 checks.  That costs one clock read per
such poll, and it is what the trigger rests on; priced against 2bf700bc
in the same ABBA design it is not detectable (window off against the
base library: -0.08% and -0.01% quiet, +0.41% and +0.29% shared, at 20
and 200 us, every range overlapping).

`xtc_par_set_spin`, the report's alternative, is NOT added: the window
meets the case without it, and a setter would hand the caller a knob it
would have to drive from the same signal the pool already has, on a
cadence it cannot know, with its write racing every poller's read.

## CHANGED (2.6): an exposition scale for counters and gauges

`xtc_hist_set_scale` gave a histogram an exposition factor, but a
counter and a gauge rendered their `int64_t` as is, so a counter of
fractional seconds kept in nanoseconds (the cheap thing to keep on a hot
path) could not render as Prometheus seconds, and a family of them had
to stay hand-written outside `xtc_metrics_write_prometheus` (davros,
report 31).  2.6 adds `xtc_metrics_set_scale(metric, scale)` for a
registered counter or gauge and a `scale` field in
`xtc_metric_family_opts_t`, which applies to every child of a counter or
gauge family.  `xtc_counter_read` and `xtc_gauge_read` are unaffected:
the hot path keeps its integer and only the exposition multiplies.

A scaled sample renders as the shortest decimal that reads back as the
same double, so a 1 ns step survives a 1e-9 factor (1 ns reads
`1e-09`, 1.5 s `1.5`, 2^53 ns `9007199.254740993`).  An UNSCALED
counter or gauge still renders as the integer it always did, byte for
byte, so an existing scrape is unchanged.

**Setting a scale changes what a scrape of that metric reads.**  Set it
once at setup, before the first scrape; changing it under a live
dashboard reinterprets the series without renaming it.  A histogram
keeps its own setter (`xtc_metrics_set_scale` refuses one, as it refuses
a dist, an unregistered handle, and a factor outside [1e-300, 1e300]),
and so does a histogram family (`hist_scale`; `scale` on one is
`XTC_E_INVAL`).  A family's children have no setter of their own: the
family's factor is theirs.

The optional second half of report 31, a counter whose value a scrape
callback provides (a "collector" in other Prometheus clients), is NOT in
2.6.  See *A counter cannot be set, and no callback provides its value*
below for why and what to do instead.

## A counter cannot be set, and no callback provides its value

**Status:** DEFERRED to 3.x, deliberately, as of 2.6.

Every libxtc counter accumulates: `xtc_counter_inc` and `_add`, never a
set.  A consumer whose count lives in ANOTHER object (a device worker's
job total, a backend module that links no libxtc) therefore cannot put
that object's value on the page as a counter.  It must either add the
delta since its last scrape and keep the previous value, or register the
series as a gauge, which gives up the `_total` counter type that
`rate()` needs.  Report 31 asks for the third option other clients have:
a callback the scrape calls, which returns the value.

2.6 does not add it, for two reasons that are about the contract rather
than the code:

- **The threading rule is the hard part, and it is not a small one.**
  The page is rendered under the registry lock, which every
  `xtc_counter_create`, `_destroy`, `xtc_metrics_set_help` and
  `_set_scale` takes.  A callback invoked there runs on the scraping
  thread with that lock held, so it may not create or destroy a metric,
  set help or a scale, or block on anything that would (a deadlock the
  caller cannot see from the signature).  Rendering it outside the lock
  instead means a snapshot pass over the registry before the render,
  which changes when every OTHER metric is read and makes the page no
  longer one consistent instant.
- **The lifetime rule needs a quiesce the registry does not have.**  "The
  callback is never called after the child is removed or the family
  destroyed" has to hold against a scrape already inside the callback on
  another thread, which is a reference count and a wait on the child, not
  a field.

Both are answerable, and the shape that answers them (a scrape-time
collector pass, with its own lock discipline) is a 3.x design, not a
field appended to a 2.x struct.  Meanwhile the per-scrape delta works and
costs one subtraction: read the owning object, `xtc_counter_add` the
difference from the value last scraped, keep the new value.  That is
exactly what the callback would compute, with the bookkeeping in the
consumer where the ownership already is.

## CHANGED (2.4): labelled metric families

`xtc_counter`, `xtc_gauge` and `xtc_hist` have no labels, so a consumer
with per-status or per-device series rendered those families itself,
outside `xtc_metrics_write_prometheus` (davros, report 21.6).  2.4 adds
`xtc_metric_family_create` (a kind, a name, help, and 1 to 8 label
names) and `xtc_metric_family_counter` / `_gauge` / `_hist`, which
return the child for a tuple of label values.  The page renders a
family once, one HELP and TYPE, a labelled sample per child;
`promtool check metrics` accepts it.  The family's cardinality is
bounded (1024 children by default, 64 for a log-linear histogram,
`max_children` up to 65536): past it a new tuple gets `XTC_E_RESOURCE`
and no child, existing children keep working, and
`xtc_metric_family_refused` counts the refusals.  Each child is a
per-CPU sharded metric: on 48 CPUs a counter child holds 3.3 KiB, a
fixed-bound histogram 28 KiB and a log-linear one 245 KiB.  A label
value must be UTF-8 (`XTC_E_INVAL` otherwise), and a family cannot take
a name already on the page (`XTC_E_EXIST`).  A plain metric created
later under a family's name is not refused (its create has no such
error) and breaks the page: `promtool` rejects the second TYPE line.
`xtc_metrics_iterate` reports a family as the new kind
`XTC_METRIC_FAMILY`; a visitor that switches over the kind needs a
default.

## CHANGED (2.4): a connection fd's TLS session, and a handshake with a deadline

A server whose writers hold only a connection fd kept its own
fd-to-session table (davros, report 21.11), and each consumer wrote the
same WANT_READ / WANT_WRITE loop around `xtc_proc_wait_fd` to bound a
handshake.  2.4 adds:

* `xtc_tls_by_fd(fd)`: the session `xtc_tls_create` made for the fd,
  or NULL.  Every backend binds the fd at create and unbinds it at
  destroy; a custom-transport session has no fd and is never found.
  The lifetime stays the caller's: destroy a session only when no
  writer can still look it up, then close the fd.  The table is bounded at fd 16777216 (2^24): `xtc_tls_create` on an
  fd at or above it returns `XTC_E_RANGE`, which it did not before 2.4.
  Reaching it takes about 16.7 M descriptors open at once, or a dup2
  to a high number.
* `xtc_tls_handshake_deadline(tls, deadline_ns)`: the whole handshake
  under an absolute `xtc_clock_mono` deadline, parked (mail-blind) on a
  proc, `poll(2)` off one; `XTC_E_AGAIN` when the deadline passes.

A TLS socket at the `xtc_net` level (every read and write on the fd
going through the session) was the larger alternative and was not
taken: the io layer has no per-fd read/write hook to hang it on, and
the lookup removes the table the consumer keeps.  Both work on every
backend (`--with-tls=none` finds no session and refuses a NULL one).

`--with-tls=openssl` (and `libressl`) now take their flags from
`pkg-config openssl` when the header is not on the default path, as on
Nix.

## CHANGED (2.4): `xtc_aio` opens, stats, renames, unlinks and lists directories

A fiber that needed a path operation had to block its loop in
`xtc_fs_open` / `xtc_fs_rename` (or hand-wrap it in `xtc_blocking_run`).
2.4 adds `xtc_aio_open`, `xtc_aio_stat`, `xtc_aio_rename`,
`xtc_aio_unlink` and `xtc_aio_dir_read`, which park the fiber like the
data ops.  On io_uring the first four use `IORING_OP_OPENAT`, `STATX`,
`RENAMEAT` and `UNLINKAT` (probed once; a kernel without them offloads);
the directory read, and every op on the other backends, runs on the
blocking pool.  The kernel tries io_uring's path ops inline and
non-blocking first and hands them to its io-wq threads only when they
would block.  `xtc_aio_open` never blocks in the open itself on any
backend (a FIFO with no writer opens at once, as with OPENAT's first
attempt), so a FIFO cannot hold a pool thread.  The one open that does
wait is a file under another process's conflicting lease (F_SETLEASE):
the non-blocking attempt fails EAGAIN, and without the caller's
`XTC_FS_NONBLOCK` the open is made again, blocking, on the pool, which
waits for the lease break (up to lease-break-time, 45 s by default)
with the fiber parked.

`xtc_aio_dir_read` returns the names sorted bytewise in one block the
caller frees with `xtc_free`.  A kill during any of them is held until
the op ends, and the call closes the fd or frees the names before the
kill unwinds the proc.  Inside an enclosing mask (`xtc_uncancelable`,
`xtc_bracket`'s acquire) the kill waits for that mask, and the call
returns the fd or the names as usual.

Under the simulator each op takes a seeded latency and can fail with
EIO, by default before it takes effect and with
`xtc_sim_io_ns_eio_applied_enable` after it.  `xtc_sim_io_ns_enable` /
`xtc_sim_io_ns_crash` model a power cut: a create, rename or unlink that
no directory fsync covered is undone, and with `xtc_sim_io_wb_enable`
armed each file keeps only what its last fsync covered.  An fsync that
fails with a seeded EIO covers nothing, so a store that ignores the
error loses the data in the crash.
`test_sim_aiofs` runs a checkpoint store under all of them; planted bugs
106, 107, 108 and 109 (a rename's EIO reported as done, a killed open
that leaks its fd, a file fsync that does nothing, an fsync's EIO
reported as done) are each caught within the first six seeds.

## CHANGED (2.4): `xtc_osproc` runs a program on Windows, and the `alarm` shim can be cancelled

From davros's port (report 25, items 25.6 and 25.7).

**`xtc_osproc` was `XTC_E_NOSYS` on Windows**, so davros runs its update
check's `curl` with its own `posix_spawnp` on POSIX and its own
`CreateProcess` on Windows.  2.4 implements the `opts.argv` path there,
with the same contract as POSIX: `CreateProcess`, the argv joined into a
command line `CommandLineToArgvW` parses back, the program resolved in
the parent (`SearchPath` over PATH alone, so `CreateProcess` is never
left to split an unquoted path at a space and run `C:\Program.exe`, and
the current directory is not searched unless PATH asks for it -- an
empty PATH element, which means the current directory in `execvp` too),
`RegisterWaitForSingleObject` on the process handle for a wait that
parks a fiber instead of polling (the counterpart of the Linux pidfd
path), `TerminateProcess` for `SIGKILL`, `SIGTERM` or `SIGINT`, and the
same waitpid-style status encoding, so `WIFEXITED`, `WEXITSTATUS`,
`WIFSIGNALED` and `WTERMSIG` read it as on POSIX.

The child inherits none of the parent's handles: it gets a
`PROC_THREAD_ATTRIBUTE_HANDLE_LIST` holding nothing but the three
standard handles, which is the Windows counterpart of the POSIX child's
pre-exec descriptor sweep.  That also closes the other half of report
25.1 for this path: with `bInheritHandles` TRUE and no handle list, a
child inherits every inheritable handle of the parent, and davros saw
exactly that -- a `curl.exe` holding the server's listening socket kept
the port open after the server exited.

Two options still decline with `XTC_E_NOSYS` rather than approximate.
`opts.fn`, the fork-a-callback child, exists so the child starts as a
copy of this address space, which no Windows primitive gives; the
nearest thing is to re-run the program with a flag, which only the
program itself can arrange.  `opts.ctrl_socket` exists to talk to such a
child, so `xtc_osproc_ctrl_fd` is -1 there, `xtc_osproc_isolated_spawn`
and `xtc_osproc_call` decline, and a Windows parent that needs a channel
to an exec'd child connects to it over `xtc_net`.  A signal other than
the three terminating ones declines too: `TerminateProcess` is the only
thing to map it to, and it cannot be handled, caught or delayed.

**The `alarm()` shim could not be cancelled.**
`src/inc/compat/unistd.h` started a thread per call that `_exit(3)`d
after its own sleep, so `alarm(0)` cancelled nothing and a second
`alarm()` added a second timer.  A test that armed a guard, finished the
guarded part, disarmed it and carried on died on Windows when the first
timer fired.  It is now one waitable timer that `alarm(0)` cancels and
`alarm(n)` re-arms (`SetWaitableTimer` replaces the due time), watched
by one thread; an undisarmed guard still ends the process, which is what
the callers arm it for.  The shim is an internal header, but a program
that includes it gets the shim, so this is a correctness fix, not a test
fix.

The program search reads a `PATH` of any length (up to the 32,767
characters a Windows environment variable holds), rather than the 4096
this path first copied it into: a truncated copy lost its tail silently,
so a program in a directory past that point was not found.

## CHANGED (2.4): every socket is non-inheritable on Windows

A Windows socket handle that `socket(2)` makes is INHERITABLE, so any
`CreateProcess` with `bInheritHandles` TRUE handed the child every socket
the process held, where the POSIX paths have always set `FD_CLOEXEC`
(davros, report 25.1: its update check runs `curl.exe`, which inherited
the server's listening socket and kept the port open after the server
exited, so a new server could not bind and a client's connect was
completed by the kernel and then hung).  2.4 creates every socket with
`WSASocketW(..., WSA_FLAG_OVERLAPPED | WSA_FLAG_NO_HANDLE_INHERIT)`.
The flag is part of the creating call, so unlike `socket()` followed by
`SetHandleInformation` there is no window in which a `CreateProcess` on
another thread captures the handle; `WSA_FLAG_OVERLAPPED` is what plain
`socket()` implies and what the IOCP backend's AFD poll needs, so every
socket stays registrable.  `accept(2)` takes no flags and returns a
fresh inheritable handle whatever the listener carries, so an accepted
socket has its `HANDLE_FLAG_INHERIT` cleared afterwards and does keep
that small race; `AcceptEx` would close it but belongs to a different
I/O model than this backend's.  One adjacent leak went with it:
`xtc_thrd_wait`'s per-thread wake channel is a loopback socket pair whose
POSIX side set CLOEXEC on both ends while the Windows side did not, so a
child could hold a thread's wake channel open past the thread's exit.
`test_net_inherit` spawns the test binary as a child that inherits
everything it can and has the child report whether the handle still names
a socket, on POSIX through `fork` and `exec` and on Windows through
`CreateProcess` with `bInheritHandles` TRUE; it ran on Linux, FreeBSD,
illumos and Windows (ARM64 and x64).

## CHANGED (2.4): the TCP keepalive knobs are mapped on every platform

`xtc_tcp_opts_t` has had `keepidle_s`, `keepintvl_s`, `keepcnt` and
`user_timeout_ms` since 0.1, but the code set only the Linux names, so on
macOS and Windows (and, for `user_timeout_ms`, on the BSDs) the fields
were accepted and silently ignored and a peer that vanished without a FIN
was found after the OS default of about two hours rather than after the
tens of seconds the caller asked for (davros, report 25.8).  2.4 maps
them: Linux takes all four; FreeBSD, NetBSD, OpenBSD and illumos take the
keepalive three (illumos under the Linux-compatible names); macOS takes
the three but spells the idle knob `TCP_KEEPALIVE`; Windows takes idle
and interval together through the `SIO_KEEPALIVE_VALS` ioctl, in
milliseconds, so a caller who sets only one of them keeps the socket's
current value for the other, and has no probe count.  `user_timeout_ms`
stays Linux-only, because nothing else has "drop the connection after N
ms of unacknowledged data"; where it has no equivalent the comparable
bound is the keepalive triple.

`xtc_net_apply_tcp_opts_ex(fd, opts, &applied)` reports which knobs were
set, one `XTC_TCP_APPLIED_*` bit each, so a caller can tell an applied
option from a silent per-platform no-op, which through 2.3 looked
identical.  A bit is set only when the `setsockopt` itself succeeded, so
the mask cannot claim a knob the kernel refused; a knob left at its
default and one the platform does not have are likewise absent.  A NULL
`out_applied` is `XTC_E_INVAL`.  It is a sibling function rather than an
out field in `xtc_tcp_opts_t` because every existing signature takes a
`const xtc_tcp_opts_t *`, which a caller may legitimately hold in
read-only storage; every knob is idempotent, so calling it on a socket
`xtc_net_dial` or `xtc_net_accept` already configured learns the same
mask.  The macOS arm is written against the platform's headers and
compiles, but no macOS host was available: no macOS behaviour is claimed
for it.

## CHANGED (2.4): `xtc_net_dial_deadline`, a connect with a deadline

`xtc_net_dial` starts a non-blocking connect and returns, leaving the
caller to poll for writability and read `SO_ERROR`, so a client with a
"connect within N seconds" requirement wrote that loop itself, twice over
where it also ships on Windows (davros, report 25.9).
`xtc_net_dial_deadline(fam, host, port, opts, deadline_ns, &fd)` does it:
`deadline_ns` is an absolute `xtc_clock_mono` time (negative for no
deadline), on a fiber the call parks mail-blind so the loop keeps
running, and off a fiber the OS thread blocks in `poll(2)` (`WSAPoll` on
Windows), which a connect caller needs because a client's start-up code
runs off a loop.

The caller's deadline is `XTC_E_AGAIN`, not a new error code: every 2.4
deadline sibling spells "the time you gave me passed" that way
(`xtc_tls_handshake_deadline`, `xtc_thrd_wait`, `xtc_net_recv_frame`,
`xtc_accel_wait_fence`), and nothing is lost, because the connect's own
failure comes back in the system-error band: a kernel connect timeout is
`XTC_E_SYS(ETIMEDOUT)` and a refusal is `XTC_E_SYS(ECONNREFUSED)`, both
distinct from the caller's deadline.  On every failure path the
descriptor is closed and `*out_fd` is -1.  Two platform details are in
it.  On illumos a non-blocking loopback connect to a closed port fails
SYNCHRONOUSLY with `ECONNREFUSED` instead of reporting `EINPROGRESS` and
deferring the refusal to the poll as Linux does, so the connect's errno
is threaded out of the raw dial rather than flattened to
`XTC_E_INTERNAL`, which `xtc_net_dial` still returns as it has since 0.1.
On Windows `SO_ERROR` holds a Winsock code (10061 for a refusal, where
the CRT's `ECONNREFUSED` is 107), so the codes a connect can report are
mapped before they enter the band and anything else folds to `XTC_E_IO`:
one band value must not mean different things per platform.  The net
layer is not reachable by the simulator (its transport is raw sockets,
which the single-threaded simulator cannot run), so this has no planted
bug and no DST tier; `test_net_dial_deadline` bounds each deadline case
from both sides, so a build that ignored the deadline hangs and one that
treated it as already past fails the lower bound.

## CHANGED (2.4): `xtc_mem_avail`, how much more memory the process can take

Sizing a cache against free memory meant keeping a per-OS probe, and a
probe that errs optimistically is worse than none: the consumer that
asked for this had two arms reading the host's TOTAL memory as
"available" and sized its cache into swap (davros, report 25.10).
`xtc_mem_avail(int64_t *out_bytes)` answers it, or declines: `XTC_OK`,
`XTC_E_INVAL` for a NULL out, or `XTC_E_NOSYS` where the platform gives
no usable answer, never a guess.  Where `xtc_mem_max` is the CEILING,
this subtracts what is already in use.  What each platform reads: Linux,
`/proc/meminfo` `MemAvailable` capped by the tightest (`memory.max` minus
`memory.current`) along the process's cgroup v2 chain, so a container
sees its own headroom and a cgroup already over its limit reports 0
rather than a negative number; FreeBSD and DragonFly, the free, inactive
and laundry page counts; macOS, `host_statistics64`'s free, inactive and
purgeable pages (speculative pages are already counted inside the free
count, so they are not added twice); illumos, the `freemem` kstat;
Windows, `GlobalMemoryStatusEx`'s `ullAvailPhys`.  It is an ESTIMATE of a
moving quantity, so leave a margin rather than allocating the whole
figure, and it is a one-shot probe of tens of microseconds: read it at
start-up or on reconfiguration, not per request.  Verified by running on
Linux, FreeBSD and illumos against each platform's own arithmetic; the
macOS arm is read-verified only, no host having been available.

The memory cap itself is new to the public surface in this release.
`xtc_mem_max()` is the number to size a cache or a pool against, on Linux
the cgroup v2 `memory.max` of the process's cgroup when one is set and
otherwise the host's total physical memory, on every other platform the
host total; it returns 0 where the platform reports nothing usable, which
a caller must treat as "unknown" rather than as a budget.  **The cgroup
limit it reads is now the process's own.**  Through 2.3 the internal
reader opened `/sys/fs/cgroup/memory.max` and `cpu.max`, which is the
cgroup v2 ROOT and holds neither file, because the root cannot be
limited, so on an ordinary systemd host both fell back to the raw
hardware whatever the process was confined to: under a scope capped at 64
MiB of memory and 200% CPU on a 48-CPU, 190 GiB host they reported 48
CPUs and 190176 MiB.  Reading the root happened to work inside a
container, which is where the feature was exercised, because a cgroup
namespace makes the container's own cgroup appear as the root.  2.4
resolves the cgroup from `/proc/self/cgroup` and takes the limit the
kernel actually enforces, the minimum over the chain from that cgroup up
to the root, since an ancestor's cap binds a descendant that sets a larger
one; a level reading "max", or with no file, contributes nothing, a
container's "0::/" makes the chain one level and so behaves exactly as
before, and a cgroup v1 line makes the walk give up so the host numbers
stand.  What that changes for callers, each of which asked for the
confined number and was handed the host's: `xtc_res`'s default
tracked-allocation cap, `xtc_exec_create`'s default loop count under a CPU
quota (2 rather than 48 in the scope above; a caller that passes
`n_loops` is unaffected), the blocking pool's steady-state size, the
adaptive spin cap, `xtc_runtime_info`'s `n_cpus_online`, and the tuning
advisor's thresholds.  Neither call is cached: each reads the platform
again, since hotplug, a new affinity mask and a rewritten cgroup limit all
move the answer, and on a 48-CPU Linux host `xtc_mem_max` costs about 18
us and `xtc_ncpus` about 21.  New symbols: `xtc_mem_avail`, `xtc_mem_max`
(`XTC_2.4`).  See `xtc_free(3)`.

## CHANGED (2.4): `xtc_thread_set_qos`, a power class for a thread and for libxtc's own

Windows applies EcoQoS, meaning the E-cores and a lower clock, to any
process that is not in the foreground, which includes everything run over
ssh, and a compute thread so throttled runs at a fraction of its speed: a
consumer measured a decode loop at 14.4 tok/s against 34.3, and prefill
at 44 against 119, on one hybrid laptop part (davros, report 25.2).  Its
workaround was a process-wide `SetProcessInformation`, which is too coarse
for a server that wants its compute threads fast and its housekeeping
threads efficient, and it could not reach the threads libxtc starts at
all.

`xtc_thread_set_qos(cls)` puts the CALLING OS thread in
`XTC_QOS_DEFAULT`, `_EFFICIENT` or `_PERFORMANCE`, and
`xtc_exec_opts_t.qos` and `xtc_par_opts_t.qos` (both appended) name the
class for the threads libxtc starts.  Each such thread applies the class
to ITSELF as it comes up, because both platform mechanisms act on the
calling thread: there is no way to set it from outside, and a fiber
calling the function directly would class whichever loop thread it
happens to be running on.  Windows is
`SetThreadInformation(ThreadPowerThrottling)`; macOS is
`pthread_set_qos_class_self_np`, with `QOS_CLASS_USER_INITIATED` for
PERFORMANCE and `QOS_CLASS_BACKGROUND` for EFFICIENT.  Everywhere else,
Linux included, the call is `XTC_E_NOSYS`: Linux has no per-thread power
class, and mapping onto `nice` would make one call mean a different thing
on the platform most consumers run.  An undefined class is `XTC_E_INVAL`
BEFORE any platform call, so a typo never reads as "this platform has no
classes", and `xtc_exec_create` and `xtc_par_create` refuse one before
starting a thread.  `XTC_QOS_EFFICIENT` is a REQUEST, not a cap: nothing
stops the scheduler from running the thread fast anyway, and nothing here
bounds CPU time.  Under the simulator the class is validated and not
applied, as `xtc_thread_set_cpus` already does for a CPU set, so a seeded
run does not depend on the host's scheduler.  On macOS the class is the
only placement lever there is, since that platform does not pin
(`xtc_thread_set_cpus` is `XTC_E_NOSYS`): PERFORMANCE biases onto the
P-cores and EFFICIENT onto the E-cores.  The loop threads' DEFAULT is
unchanged from 2.3, which already asked macOS for
`QOS_CLASS_USER_INITIATED`; an explicit `qos` overrides it.

Measured on one Windows 11 host over ssh with the window not in the
foreground, 7 samples per class with the classes interleaved:
`XTC_QOS_EFFICIENT` cost 16% of throughput reproducibly on both ARM64
native and emulated x64, which is the scheduler acting on the class, and
PERFORMANCE was within noise of the default (0.995 to 1.031) because that
host's default was not being throttled in the first place.  So the
mechanism is verified and the large win the report describes is NOT
reproduced here: a consumer on a hybrid laptop should expect it, one on a
host Windows does not throttle should expect none.  The macOS arm is
read-verified only, no host having been available.  The blocking pool is
deliberately NOT given a class knob: it has no public options struct, so
adding one is a larger API change than this needs, and a consumer that
wants those threads classed calls `xtc_thread_set_qos` from the work it
submits.  New symbol: `xtc_thread_set_qos` (`XTC_2.4`).  See
`xtc_thread(3)`.

## CHANGED (2.4): `xtc_par`, a fork-join pool for compute, and where its threads run

A fiber that ran a multi-millisecond compute step tripped the loop's
stall budget and blocked every other fiber on that loop, so compute had
to leave the loop threads, and nothing here fitted: `xtc_barrier` parks
fibers and sleeps a thread on a condition variable at once (a consumer
measured its own pool 10 times slower with the barrier in it),
`xtc_blocking` is request/response rather than fork-join, and
`xtc_notify`'s poll shares one process-wide cap of a quarter of the CPUs,
which a pool of 8 workers on a smaller host exceeds (davros, report 21.1).
There was also no way to ask which CPUs are SMT siblings or which cores
are the fast ones (21.2), and a plain thread could not wait for an fd
and an `xtc_notify` together, so each GPU module carried its own eventfd
and poll loop (21.7).  2.4 adds three pieces, in two new experimental
headers, `xtc_par.h` and `xtc_thread.h`.

* **`xtc_par`**: `xtc_par_create`, `_run`, `_destroy`, `_stats` and
  `xtc_inspect_pars`.  A pool of `n_workers` participants, the
  `xtc_par_run` caller being worker 0 and the pool owning the other
  `n_workers - 1` OS threads.  `xtc_par_run(p, fn, arg, n, chunk)` splits
  [0, n) into chunks (`chunk` 0 picks `n / (n_workers *
  chunks_per_worker)`, the latter 8 by default), gives each worker the
  same slice every dispatch so its rows stay in one core's cache, and
  returns when every item has run.  Two calls with one worker index never
  overlap, so per-worker scratch indexed by it needs no lock.  The join
  waits only for the workers that took part: an idle worker steals from
  the end of a busy worker's slice, and a worker that has not woken when
  the work runs out is not waited for, so a worker whose core another
  process holds costs its share of the step rather than the step.
  Between dispatches a pool thread polls for `spin_ns` (100 us by
  default) and then sleeps on one futex word, so a dispatch that wakes
  seven sleepers costs one wake system call: `futex(2)` on Linux,
  `_umtx_op` on FreeBSD, `WaitOnAddress` on Windows, and a table of 64
  hashed mutex and condition-variable buckets on macOS, illumos, the
  other BSDs and AIX.  One dispatch runs at a time (`XTC_E_STATE` for a
  second, including from inside `fn`), and the caller blocks: on a loop
  thread that stalls every fiber of that loop, which `xtc_par_stats`
  counts as `loop_dispatches` so the cost is visible.  On a proc a
  dispatch masks kills, and an exit inside `fn`, or a destroy of the
  parked fiber's loop, drains the dispatch before the stack unwinds, so
  `arg` may live on the dispatching proc's stack.  A fault inside `fn` is
  never contained: the pool threads are using the faulting fiber's
  frames, so it ends the process, as a fault in
  `xtc_proc_critical_enter` does.  Threads are named `name/i` and
  register with `xtc_thread_register`, so their sends carry a pid;
  `xtc_inspect_pars` reports one `xtc_par_info_t` per worker and
  `xtc_dump` prints a `par` line for each.  Under the simulator a pool
  has no threads: `xtc_par_run` steps the caller and `n_workers - 1`
  virtual workers through the same join, claim, steal and leave code on
  the calling thread in a seeded order, one in eight sleeping past the
  dispatch, so a consumer's DST covers its partitioning and replays from
  the seed (RNG stream `XTC_SIM_RNG_PAR`, appended, so
  `XTC_SIM_RNG_NSTREAMS` goes from 10 to 11).  Planted bug 100
  (`PAR_LEAVE_EARLY`, a worker that leaves the join gate before its
  chunks have run) is caught from the first seed.  Pinning is the
  caller's decision and not the default: on a 20-CPU host with 8 workers
  and a busy loop on one worker's CPU, an unpinned pool kept 88 to 93% of
  its quiet throughput and a pinned one 54 to 63%, since a pinned worker
  cannot leave its core and its chunks wait for the others to steal them.
* **`xtc_topology` and `xtc_thread_set_cpus`**.  `xtc_topology` fills one
  size-first `xtc_topo_cpu_t` per usable CPU, the CPUs `xtc_ncpus`
  counts: its logical id, the lowest CPU of its SMT sibling set, its
  package, the lowest CPU sharing its L2 and its last-level cache, its
  NUMA node, a capacity relative to the fastest CPU (1 to 1024), and a
  performance class (0 the fastest).  Every group id is the lowest CPU of
  the group, so two CPUs share a core or a cache exactly when the ids
  match; a field the platform does not report is -1, capacity 0, and
  nothing is guessed from a model string.  A call reads several files per
  CPU (about 2.7 ms for 48 CPUs on Linux) and nothing is cached, because
  hotplug, turbo and ITMT change the answer while the process runs: read
  it at start-up and keep the result.  `xtc_thread_set_cpus` pins the
  CALLING thread, which is the form that fits, since libxtc has no public
  thread handle and both platform mechanisms act on the calling thread;
  on a loop thread it moves every fiber of the loop.  Per platform:
  Linux reports everything; FreeBSD has no package or performance class;
  illumos has no L2 or performance class and `processor_bind` binds to one
  CPU, so a longer list is `XTC_E_NOSYS`; Windows covers processor group
  0 (CPUs 0 to 63) and reports no frequency, so capacity is 0; macOS
  returns `XTC_E_NOSYS` from both, having neither a per-CPU core id nor
  hard affinity.  Under the simulator `xtc_topology` describes a fixed
  synthetic 8-CPU host (two SMT P-cores on CPUs 0 to 3, four E-cores on 4
  to 7) and `xtc_thread_set_cpus` checks its set against that host and
  pins nothing, so a seeded run that sizes a pool from the topology
  replays on any machine.
* **`xtc_thrd_wait`**: a plain OS thread waits on fds and `xtc_notify`
  objects together, with a timeout.  Each item is an fd with its events
  or a notify; on return each item's `revents` says whether it fired and
  `*out_ready` counts them.  An fd is level-checked and left as it is; a
  notify's signal is consumed exactly once, and `xtc_notify_signal` now
  serves a parked fiber first, then the oldest thread in `xtc_thrd_wait`,
  and otherwise stores the signal.  POSIX is `poll(2)` over the fds plus
  a per-thread eventfd (a pipe off Linux), one path under every io
  backend; Windows is `WSAPoll` over SOCKETs plus a per-thread loopback
  socket pair, so an item's fd must be a SOCKET there and an arbitrary
  HANDLE is not supported.  The timeout keeps its nanoseconds on Linux
  and FreeBSD, sleeps to the next 1 ms tick on illumos, and rounds up to
  whole milliseconds elsewhere.  A fiber gets `XTC_E_STATE` (use
  `xtc_proc_wait_fd` and `xtc_notify_wait`), and so does the simulator's
  own thread while a simulation is active, in any build, since nothing
  could end the wait.  The wait blocks in the kernel, so it is not
  simulated: hand a device's completions to a run with
  `xtc_sim_external_begin`.  Completing an `xtc_future` from a foreign
  thread needed nothing new; `xtc_promise_set` always allowed it, and
  `test_thrd_wait` `/foreign_promise` now shows it.
* **A spin budget per `xtc_notify` and per `xtc_barrier`**, asked for in
  21.1.  `xtc_notify_create_opts` and `xtc_barrier_create_opts` take a
  `spin_ns`: for a notify, negative keeps today's behaviour (an untimed
  wait polls about 45 us under the shared cap, a timed wait does not
  poll), 0 never polls, and a positive budget polls that long outside the
  shared cap, timed waits included; for a barrier, 0 is the default and
  sleeps at once.  The cost is in the contract: with no budget a wake
  pays a futex wake plus the scheduler's wake-to-run, 2 to 3 us on a busy
  core and 80 to 130 us from a deep C-state, and a budget holds a CPU for
  that long on every wait that finds no signal.  Nothing polls on a
  one-CPU host or under the simulator, whatever the setting.  The barrier
  does NOT gain "wait only for the parties that joined": a barrier's
  contract is that all N arrive, and `xtc_par` is the object that waits
  for fewer.

The threads libxtc starts can also be given a power class; see *a power
class for a thread* below.  New symbols (`XTC_2.4`):
`xtc_par_create`, `xtc_par_run`, `xtc_par_destroy`, `xtc_par_stats`,
`xtc_inspect_pars`, `xtc_topology`, `xtc_thread_set_cpus`,
`xtc_thrd_wait`, `xtc_notify_create_opts`, `xtc_barrier_create_opts`.
Both new headers are the experimental tier, so their structs may still
grow mid-struct; see `docs/abi-stability.md`.  Not measured: a host with
fewer than 20 CPUs, aarch64 or Windows timings (the tests pass on both),
and there is one spin default of 100 us rather than a per-platform one.
See `xtc_par(3)`, `xtc_thread(3)`, and `xtc_sync(3)`.

## CHANGED (2.4): a directory sync, a directory mode, and three Windows `xtc_fs` gaps

From davros's port to Windows, macOS and FreeBSD (report 25, items 25.3
to 25.5, and report 21.12).  Four of the five are Windows-only; the
directory sync and the mode are new on every platform.

* **`xtc_fs_sync_dir(path)`** makes a rename, create or unlink in a
  directory durable, which nothing in `xtc_fs` could do: a caller had to
  `open(2)` the directory itself, since `xtc_fs_open` has no
  `O_DIRECTORY`.  The durable sequence for an atomic replace is write,
  `xtc_fs_fsync`, `xtc_fs_rename`, `xtc_fs_sync_dir`.  POSIX opens the
  directory read-only and fsyncs it.  On Windows NTFS journals the entry
  before the rename returns and refuses a flush of a directory handle,
  so `XTC_OK` there means the entry needed no further forcing; a path
  that is not a directory is `XTC_E_INVAL` everywhere.  An
  `XTC_FS_DIRECTORY` open flag was the alternative and lost: a
  directory fd is good for nothing else in this API (no `xtc_fs_pread`,
  no `fdopendir`), so the flag would have added a kind of descriptor
  every other call has to refuse.
* **`xtc_fs_mkdir_mode(path, mode)`**: `xtc_fs_mkdir` hard-coded 0755,
  so a directory of secrets had to be made with `mkdir(2)` instead.
  Windows has no mode bits; a mode with no group and no other bits
  (0700) becomes an explicit inheritable DACL naming the owner, SYSTEM
  and Administrators, and any other mode takes the inherited default.
* **`xtc_fs_rename` replaces a file another process holds open** on
  Windows.  It was `MoveFileEx(MOVEFILE_REPLACE_EXISTING)`, which fails
  with a sharing violation while any process has the destination open
  without `FILE_SHARE_DELETE` -- every C run-time `fopen` reader.  It
  now asks for the POSIX rename
  (`SetFileInformationByHandle(FileRenameInfoEx)` with
  `REPLACE_IF_EXISTS | POSIX_SEMANTICS`, Windows 10 1607 and later) and
  falls back to `MoveFileEx` only where the kernel or the file-system
  driver refuses the class.  Every file `xtc_fs_open` opens on Windows
  now takes `FILE_SHARE_DELETE` too, so one libxtc reader never holds
  off another's rename or unlink; this needed the open to go through
  `CreateFile` rather than the CRT's `_open`, whose share modes do not
  include it.
* **A modification time has 100 ns resolution on Windows.**
  `xtc_fs_stat` read the CRT's whole-second `st_mtime`, so a cache keyed
  on (size, mtime) saw two writes in one second as one.  `xtc_fs_stat`
  and `xtc_fs_lstat` take the `FILETIME` from the path's attributes and
  `xtc_fs_fstat` from the handle.

## CHANGED (2.4): `xtc_fs` can refuse a FIFO or a symlink before it reads it

`xtc_fs_open` had no way to refuse a symlink, and opening a FIFO with no
writer blocked the caller in `open(2)` forever (SIGTERM did not end it:
the process was in the kernel).  A server scanning a directory it
shares with others had no safe way to open a name it found there.

2.4 adds two open flags and the file's kind:

* `XTC_FS_NOFOLLOW` refuses a symlink as the last path component
  (`XTC_E_INVAL`); `XTC_FS_NONBLOCK` makes the open itself not wait (the
  flag is cleared on the returned fd).
* `xtc_fs_stat_t.kind` (appended after `is_dir`, 32 -> 40 bytes):
  `XTC_FS_KIND_REGULAR`, `_DIR`, `_SYMLINK` or `_OTHER`; a 2.3 library
  leaves it 0, `XTC_FS_KIND_UNKNOWN`.  `xtc_fs_lstat` does not follow a
  symlink; `xtc_fs_fstat` describes an open fd.

To accept only a regular file, open with both flags and check
`xtc_fs_fstat` of the fd: a stat of the path before the open leaves a
window in which the name can change.

`xtc_fs_watch_open` / `_wait` / `_close` wake a proc when an entry of
one directory changed, every change since the last wait coalesced into
one wake: inotify on Linux, `EVFILT_VNODE` on the BSDs and macOS (entry
changes only, not a write inside a file), and a 100 ms poll of the
directory's names, sizes and times on illumos, AIX and Windows.  Two
servers sharing a directory no longer need its 1 s mtime to notice each
other.  `ReadDirectoryChangesW` is not used: the IOCP backend does not
route its completion to a fiber, so Windows polls.  A watch still open
when its opening proc exits or is killed is freed then, so a watch
handed to another proc must be closed before its opener exits; any proc
may close one, and a watch takes none of the proc's 16 recovery slots.

## CHANGED (2.4): `xtc_accel_wait_fence` on FreeBSD and illumos

Accelerator support (`XTC_HAVE_ACCEL`) was Linux-only.  2.4 builds it
on FreeBSD and illumos as well, with the same wait: the fiber parks on
the fence fd through the loop's readiness backend (kqueue, event
ports) and holds no OS thread.  `xtc_accel_probe` lists
`/dev/dri/renderD*` there and fills `driver` (FreeBSD: the first word
of `sysctl hw.dri.<N-128>.name`; illumos: the owner of the node's major
in `/etc/name_to_major`).  FreeBSD and illumos have no `/dev/accel`.
The FreeBSD `driver` is best effort, as in libdrm: `hw.dri.<i>` and
the render minor are numbered separately, so on a host with more than
one GPU, one of them without a render node, or a GPU detached and
attached again, it can name another GPU's driver.  Checked only on a
single-GPU host.

* **FreeBSD (drm-kmod): DRM fences work.**  A sync_file is a LinuxKPI
  file whose `kqfilter` fires `EVFILT_READ` when the fence signals.
  Measured on an amdgpu GPU (FreeBSD 15.1, drm-612-kmod 6.12.110): a
  fiber in `xtc_accel_wait_fence` on a real SDMA-copy fence resumed
  6.1 us (p50) and 12.7 us (p99) after the fence signalled, never
  before it, over 500 copies.  The test's timing thread kept one core busy; on
  that host the wake time follows the CPU's power state, not libxtc.
  With every core idle, a thread blocked in a raw `kevent` woke 22 us
  after an eventfd write, against 1.3 us with one other core busy, and
  libxtc's wait added 1.5 to 4.5 us to either.
  `DRM_IOCTL_SYNCOBJ_EVENTFD` and `eventfd(2)` work too.
* **illumos: eventfd, pipe, and socket fences work; DRM sync_files
  and every other character device are refused.**  The solnix DRM
  ports (i915, and nvidia_drm 615.71.09) export a sync_file as a
  character device of the driver whose `chpoll(9E)` reports it
  readable at once, signalled or not: the
  DMA-buf branch of `i915_il_chpoll` in
  `src/drm-port/i915/i915_illumos.c` (around line 416 of the solnix
  tree, "MAP: implicit fences are not waited for; always ready"), and
  `nvd_chpoll` in `src/drm-port/nvidia-drm/nvidia_drm_illumos.c`.
  Measured on an Alder Lake i915: a 64 MiB batch's out fence polled
  ready 8 us after submit, while the GPU finished 25 ms later.  Parking
  on one would resume the fiber while the GPU still runs.  The fd
  carries no signature (it answers neither `SYNC_IOC_FILE_INFO` nor
  `DRM_IOCTL_VERSION`), and the process that waits may not see
  `/dev/dri` at all: the fence can arrive over a socket, or the
  process can run in a zone without it.  So on illumos
  `xtc_accel_wait_fence` (and the batch FENCE kind) park only on an fd
  that is not a character device (a pipe, FIFO, socket, or regular
  file) or on an eventfd (the eventfd driver's major, learned from
  `stat("/dev/eventfd")`; a failed stat refuses that call and is
  retried on the next).  That is the `/dev/eventfd` of the caller's
  root, the node `eventfd(3C)` itself opens, so a root whose
  `/dev/eventfd` names another driver's device (made by a privileged
  user, or copied from another host's `/dev`) misleads both:
  `eventfd(3C)` opens that device, and the wait parks on that
  driver's fds and refuses a real eventfd.  Every other character
  device is refused with `XTC_E_NOSYS`: a DRM sync_file or dma-buf,
  and also a timerfd, a signalfd, a pty, or `/dev/null`, none of
  which is a completion fence.
  An fd that `fstat(2)` cannot describe is refused too: in a 32-bit
  process `fstat` fails with `EOVERFLOW` on every solnix DRM export,
  whose minor number does not fit a 32-bit `dev_t`.
  The first refusal logs one warning per process to the default
  logger, if one is set (a refusal while none is set is not logged and
  does not use up the warning): "on illumos only an eventfd or an fd
  that is not a character device is waited on (a DRM sync_file polls
  ready early); for a DRM fence use xtc_accel_run_blocking with
  DRM_IOCTL_SYNCOBJ_WAIT".  That workaround holds one pool thread per
  wait.  The check costs one `fstat(2)` per wait (about 0.4 us).  An
  eventfd or a pipe the runtime signals (a CUDA event bridged to an
  eventfd) parks with no thread held, as on Linux.
* **The fix belongs in the port.**  A real `chpoll` for sync_file
  slots: `POLLIN` when `dma_fence_is_signaled()`, otherwise register a
  `dma_fence_add_callback()` that calls `pollwakeup()` on the slot's
  pollhead, and hand that pollhead back.  For libxtc to tell a fixed
  port's sync_file from any other character device, the fixed port
  must also answer `SYNC_IOC_FILE_INFO` on the fd, the ioctl Linux
  defines on a sync_file; solnix returns `ENOTTY` for it today.  The
  refusal could then park on an fd that answers it and keep refusing
  one that does not.  Until then, a consumer that knows its fd polls
  honestly can park on it directly with
  `xtc_proc_wait_fd(fd, XTC_IO_READABLE | XTC_WAIT_FD_ONLY, timeout_ns,
  &revents)`: the refusal sits only in `xtc_accel_wait_fence` and the
  batch FENCE kind.

## CHANGED (2.4): x86-64 musl has involuntary preemption, and musl runs libunwind

Two platform claims that said "not verified on musl" now have a musl
run behind them, made on a native x86-64 musl toolchain (nixpkgs
`pkgsMusl`, musl 1.2.5, gcc 15.3, `--with-tls=none --without-liburing`).

* **x86-64 musl has the signal-context redirect.**  The x86-64 gate
  admitted the fcontext substrate only under glibc, so on musl, where
  fcontext is the only substrate, `xtc_runtime_set_preempt_involuntary(1)`
  fell back to cooperative ticks.  The gate was a verification debt, not
  a portability one: the redirect reads and rewrites the kernel's own
  signal `ucontext`, and musl's `<bits/signal.h>` gives `REG_RIP`,
  `REG_RSP` and `gregs` the same meaning glibc's does, while the
  trampoline makes raw system calls.  With the gate gone, `test_preempt`,
  `_p1`, `_p2` and `_ring` ran 200 times each on musl with no failure,
  and the 14 `test_preempt_p2` cases that used to skip there (the
  register-file, vector-state, red-zone and per-tick-state checks) run
  and pass.  `__xtc_coro_preempt_effective()` reports 1 on musl.  The
  two remaining `_p2` skips are io_uring submission windows, absent
  because the musl build is configured `--without-liburing`.
* **libunwind backtraces work on musl.**  The libunwind tier had only
  ever been forced on glibc.  Configured with `--with-libunwind=yes`
  against a musl libunwind 1.8.3, `XTC_HAVE_LIBUNWIND` is the active
  backend and `test/m12/test_backtrace` passes both cases; a probe
  confirms `__os_backtrace_supported()` is 1, that a 4-frame capture
  comes back, and that dladdr symbolizes the names (`__os_backtrace`,
  `main`, `_start_c`) rather than emitting bare addresses.  The stock
  musl build still selects the builtin `_Unwind_Backtrace` tier, which
  also passes there.

## FIXED (2.5.0, 2.1.9): `XTC_FS_DIRECT` opened a buffered file on Linux, and the alignment was a constant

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
for the same reason (`io_bdev.c` carries the same prologue).  Affected:
every release before 2.5.0 and 2.1.9, on Linux with glibc only.  musl
defines `O_DIRECT` unconditionally and was always getting direct I/O;
the BSDs, macOS and illumos expose their own spelling by default.

Both files now define `_GNU_SOURCE` on Linux ahead of every system
header, and the query uses `STATX_DIOALIGN`.

**The alignment values a Linux caller sees change.** They were
4096/4096/4096 and are now what the kernel reports for that file: on
ext4 and XFS over a 512-byte-logical NVMe, a memory alignment of 8 and
an offset and length granularity of 512.  A caller that honours what
`xtc_fs_dio_align` returns needs no change, and one that hardcoded 4096
still works, because 4096 satisfies a 512-byte requirement; a caller
that widens every read to 4096 can now read less.  The 4096 fallback
remains for kernels before 6.1, for file systems that report no
alignment, and for a C library whose header predates the constant (musl
1.2.5 defines neither `STATX_DIOALIGN` nor the `stx_dio_*` members).

Asking the kernel exposed a second defect, fixed in the same change.
ext4 and XFS report `stx_dio_mem_align` 4, which is below
`sizeof(void *)`; `xtc_fs_dio_alloc` rejected it with `XTC_E_INVAL`,
where `xtc_fs.h` promises only `XTC_OK` or `XTC_E_NOMEM`, because C11
`aligned_alloc` requires at least that much. Setting `O_DIRECT` without
this would have turned a silently-buffered open into a hard allocation
failure for every Linux caller.  `xtc_fs_dio_align` now reports a
memory alignment of at least `sizeof(void *)`: a stricter alignment
always satisfies a looser one.

`test/m1/test_dio` gained four cases, each of which defines
`_GNU_SOURCE` for itself, since inheriting the omission is what left
this untested: a translation unit that cannot name `O_DIRECT` has
nothing to assert.  `/odirect_set` checks `fcntl(F_GETFL)` after the
open and failed before (`0 == 16384`); `/align_matches_statx` asks
`statx` itself and failed before (`4096 == 512`); `/align_usable`
guards the `dio_align` and `dio_alloc` pair against the alignment
floor; `/aio_direct_read` performs a direct read through `xtc_aio` at
the reported alignment, which is the path a consumer uses.  Run on ext4
and on XFS.

**A `xtc_bdev` buffer on a real device must be aligned too, and the
library now says so before the kernel does.** Reviving `O_DIRECT` also
revived `xtc_bdev_open`'s reopen of a real block device, which binds
the caller's buffer ADDRESS to the device's DMA alignment
(`/sys/block/<d>/queue/dma_alignment`) on top of the offset and length
rules `xtc_bdev.h` already stated.  A `malloc` buffer need not meet it:
on a loop device and an md RAID here, whose alignment is 511, a
4096-byte `xtc_bdev_pread` through one failed `EINVAL` where 2.4 (whose
reopen never compiled) read the bytes through the page cache.  On an
NVMe reporting 3 every buffer passes, so the failure depends on the
host's device and no CI runner sees it.  `xtc_bdev_open` therefore asks
`xtc_fs_dio_align` once, when the direct reopen succeeds, and
`xtc_bdev_pread` / `xtc_bdev_pwrite` screen the buffer address against
it, returning `XTC_E_INVAL` -- the code the two existing rules use --
rather than letting the kernel answer `EINVAL` for a length it happens
not to tolerate (Linux 6.12 accepts a misaligned 512-byte read on a
loop device and refuses a 4096-byte one).  `xtc_fs_dio_alloc` gives a
buffer that passes.  The buffered path a regular file takes is
unchanged: nothing was reopened, so a `malloc` buffer at any address
still works.  `test/m2/test_bdev` gained `/dev_buffer_alignment`, which
runs against the device `XTC_BDEV_TEST_DEV` names and skips otherwise,
and `/file_buffer_any_address`, which pins the buffered path.
2.1.9 carries the screening with the reopen, so the rule and the code
that enforces it arrive together on both lines; it needs no new symbol,
because `xtc_fs_dio_align` is already public on 2.1.

The Windows gap is unchanged and is not a regression: `XTC_FS_DIRECT`
is accepted and ignored there, because `FILE_FLAG_NO_BUFFERING`
requires `CreateFile` and does not compose with the C run-time
descriptors this interface returns.  `xtc_fs.h` claimed otherwise and
now says so.

## CHANGED (2.5): TLS session resumption, opt-in, with a shared ticket key

Every backend turned session tickets and the session cache off with no
way to opt in (`tls_openssl.c` set `SSL_SESS_CACHE_OFF` and
`SSL_OP_NO_TICKET`; the other four never set resumption up at all),
documented as a hardening default.  So a client that reconnects paid a
full handshake every time: a round trip and an asymmetric operation on
both ends.  That falls on any client that does not pool its connections,
any load balancer that closes idle ones, and any client behind NAT
(davros, report 29.5, whose ROADMAP kept this open on libxtc).

The default is unchanged.  `xtc_tls_opts_t.session_tickets` (a ticket
lifetime in seconds) turns tickets on, for a server and for the client
side that keeps what a server sends, and `.session_cache_size` (entries)
turns on a server's session-ID cache, which is per process and matters
mainly for a TLS 1.2 peer, since TLS 1.3 resumes only through tickets.
A client saves its session with `xtc_tls_session_get` and offers it on
the next connection with `xtc_tls_session_set`;
`xtc_tls_session_reused` says whether a handshake actually resumed, so a
caller can check instead of assuming.
`xtc_tls_ctx_set_ticket_keys(ctx, keys, len)` loads the keys a server
tickets under, which is how several server processes behind one address
resume each other's tickets: give them the same keys.

A key is `XTC_TLS_TICKET_KEY_LEN` (80) bytes, 16 of key name plus a
32-byte encryption key and a 32-byte MAC key, and `len` is 80 (one key)
or 160 (two).  The first key issues new tickets; a second is accepted
for decrypt only, which is what makes a rotation seamless: call again
with the new key first and the outgoing key second, and a ticket already
in a client's hands still resumes while new ones use the new key.

Getting that pair took more than the report assumed.  OpenSSL's simple
key loader, `SSL_CTX_set_tlsext_ticket_keys`, holds exactly ONE key
(measured against OpenSSL 3.5.9: it takes 80 bytes and rejects 160), so
a rotation through it invalidates every ticket already issued.  The
OpenSSL backend therefore does the ticket crypto itself through
`SSL_CTX_set_tlsext_ticket_key_evp_cb` (AES-256-CBC with HMAC-SHA-256,
what OpenSSL's own default callback does), which is the only way to
decide per arriving ticket which of two keys its name selects.  A ticket
that arrives under the previous key resumes AND gets a fresh ticket
under the current one, so a rotation converges rather than lingering.

Backends differ, and a knob a backend cannot honour is `XTC_E_NOSYS`
from `xtc_tls_ctx_create` rather than silently ignored.  OpenSSL does
everything (BoringSSL lacks the callback, so the key loader is NOSYS
there).  GnuTLS and mbedTLS do tickets with a SINGLE key, so a key pair
is NOSYS and a rotation there does invalidate the outgoing key's
tickets; mbedTLS also reports no reuse predicate, so
`xtc_tls_session_reused` is 0 there, meaning "cannot tell".  wolfSSL
does tickets and the session calls, but its shared-key hook is a
callback that implements the ticket AEAD itself, so the key loader is
NOSYS and two wolfSSL servers cannot be made to resume each other's
tickets through this API.  SChannel resumes on its own through a cache
it manages and offers no control over it, so both knobs and all four
calls are NOSYS.  `session_cache_size` is OpenSSL-only; the other four
refuse it.  The per-backend table is in `xtc_tls(3)`, "Backend support".

Security, stated in the header and the man page: a ticket key encrypts
session state the client holds and replays, so whoever learns one can
decrypt the resumption secrets of every session ticketed under it,
including sessions already recorded off the wire.  That forward-secrecy
cost is why the key must be secret, must be rotated, and why the default
stays off.

Measured on werk over loopback (OpenSSL 3.5, the TLS 1.3 default, 100
connections each): a full handshake costs 1134 us per connection with
tickets on and 1124 us with resumption off, and a RESUMED reconnect
costs 599 us, so resumption saves 47% of a reconnect.  The net and TLS
layers are not reachable by the simulator, so this has no planted bug
and no DST tier; `test/m18/test_tls_resume.c` guards it natively on
whichever backend is configured, SKIPping a case whose backend answers
`XTC_E_NOSYS`: the default does not resume, tickets on plus a saved
session does, two server contexts with the same key resume each other's
tickets, and after a rotation the previous key still decrypts while the
one before it does not.

## CHANGED (2.5): the host lookup runs off the loop thread, and a deadline covers it

Five calls in `xtc_net.h` resolve a host name: `xtc_net_listen`,
`xtc_net_dial`, `xtc_net_dial_deadline`, `xtc_net_udp_sendto` and
`xtc_dns_resolve`.  Through 2.4 each ran `getaddrinfo(3)` on the calling
thread before anything else, so on a fiber it stalled every fiber
sharing that loop for as long as the resolver took, and
`xtc_net_dial_deadline`'s deadline did not start until the lookup had
finished.  The header and `xtc_net(3)` said the call parks "so the loop
keeps running other work", which read as if the deadline bounded the
whole connect.  The consumer that reported it (davros, report 29.1) ran
its OTLP exporter as a proc on the server's loop and posted each batch
with a 2 s deadline; the collector's Kubernetes service name took the
resolver 3.9 s to reject, so every batch stalled the loop for 3.4 to
3.7 s, a chat took 3.42 s instead of 0.11 s, and it moved the exporter
to a thread of its own.

Where the lookup now runs depends on the caller.  A numeric host (an
address literal, or NULL / `""` for the wildcard) needs no resolver, so
it is parsed in place and the common case pays nothing.  A name on a
fiber is resolved on the blocking pool while the fiber parks, so the
loop keeps serving its other fibers.  A name off a fiber is resolved on
that plain thread, which stalls nothing else.  And a deadline bounds the
lookup from either kind of caller: `xtc_net_dial_deadline` and the new
`xtc_dns_resolve_deadline(hostname, port, fam, deadline_ns, out_addr,
out_addr_size)` return `XTC_E_AGAIN` when the deadline passes first,
the same code every 2.4 deadline sibling uses for "the time you gave me
passed".

What a deadline bounds is the CALLER's wait, not the lookup: a
`getaddrinfo` already in flight cannot be cancelled, so the pool thread
runs it to the end and its result is discarded.  The job is owned by the
pool and reference-counted for exactly that reason -- a caller that gave
up at its deadline has dropped its reference and returned, and the pool
thread frees both the job and the `addrinfo` nobody took.  Nothing the
pool writes points into the caller's frame after the caller moved on.
Without a deadline the lookup is not bounded on either kind of caller;
a caller that needs a bound must give one.  A fully asynchronous
resolver (c-ares-style, with its own sockets on the loop) would bound
the pool thread too; it is not implemented, and the header's TODO saying
one was coming is now a description of this split instead.

The net layer is not reachable by the simulator (its transport is raw
sockets, which the single-threaded simulator cannot run), so this has no
planted bug and no DST tier.  `test/m2/test_net_resolve.c` guards it
natively, making the resolver slow with the `net.lookup.getaddrinfo`
injection point rather than a nameserver, so it runs in CI with no
network: a dial whose lookup cannot meet the deadline returns
`XTC_E_AGAIN` at the deadline, a second fiber on the same loop runs
while that lookup is stuck, `xtc_dns_resolve_deadline` holds its
deadline on a fiber and off one, and a numeric host completes with the
pause armed.  Restoring the pre-2.5 inline lookup hangs the first case.

## FIXED (2.5.0, 2.1.9): `xtc_dns_resolve` did not start Winsock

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

## FIXED (2.4.0, 2.1.8): a fiber that died inside an RCU read side held every grace period

A proc that was killed (`xtc_exit_pid`), exited (`xtc_exit_self`) or
took a contained fault inside `xtc_rcu_read_lock` unwound past its
`xtc_rcu_read_unlock`, and `xtc_loop_destroy` freed the fibers parked on
a loop without their reader slots.  Either way the slot stayed in its
read side for good, and every later `xtc_rcu_synchronize` in the process
waited forever; a recycled task struct inherited the open read side too.
A server whose clean shutdown killed or abandoned a connection fiber
inside a read side hung in its store's close.  Every release with
fiber reader slots is affected (1.x through 2.1.7 and 2026.11.23).  The
loop now ends such a fiber's read side when the fiber finishes (however
it ends) and when its loop is destroyed.  A loop that has stopped but
still exists keeps its parked fibers' read sides, since it may run them
again: stop those readers, or destroy the loop, before synchronizing.
`test/m13/test_rcu` `/dead_fiber_read_side` (exit, kill, destroy and
recycle) hung on each route before and passes after; `test_sim_rcu`'s
dead phase catches planted bug 141.

## CHANGED (2.4): `xtc_rcu_retire_async`, reclaim without a later synchronize

`xtc_rcu_retire` frees an object only in a later `xtc_rcu_synchronize`,
so an object whose last reader leaves after the writer's last
synchronize stays allocated until someone calls it again (davros report
21.8: a multi-gigabyte model mapping).  `xtc_rcu_retire_async(p, fn)`
(new in the XTC_2.4 node) hands `p` to one libxtc thread that waits out
the grace period and runs `fn` there, about 12 us after the last reader
leaves; `fn` never runs on a reader's thread (except for what
`xtc_rcu_fini` frees, on its caller's thread).  `xtc_rcu_fini` frees
what is pending before it returns, a fork child starts its own thread,
and a simulator build reclaims with a fiber of the run instead of a
thread (the tests of the simulator see the reclaimer's logic, which a
native build runs on its thread).
At most 65,536 retirements are pending; above that it returns
`XTC_E_AGAIN` at once, never waiting (so a caller may hold a lock its
readers wait on), and the caller falls back to `xtc_rcu_retire` as for
`XTC_E_NOMEM`.  Unbounded, four threads retiring as fast as they could
grew the list to 1.2 million records and 164 MiB in 10 s and `xtc_rcu_fini`
then took 4 s; with the bound the process stays at 13 MiB and fini takes
under 10 ms.  `test/m13/test_rcu` `/retire_async_bound` holds a lock a
reader waits on while it fills the list and checks the refusal is
immediate.
`xtc_rcu`'s fork handler is registered when the library loads, runs in
the child only, and makes no call at all: it assigns static initializers
to the locks and condition variables and rebuilds the child's state with
plain stores, before `fork` returns.  It has to, because on FreeBSD
`pthread_cond_init` allocates with the public `calloc` and child handlers
run in registration order, so a handler that allocated would hang every
fork child of every program linked against libxtc; and a *prepare*
handler that took an rcu lock would deadlock the parent inside `fork`.
In the child, the read sides of the forking thread and of every fiber
whose slot was first registered on it are kept; every other slot is
dropped, since its thread does not exist there.  A kept but unresumed
reader holds the grace period open just as a stopped loop's does, and
`xtc_loop_fini` in the child releases it; a fiber whose slot was first
registered on another thread is not kept and must not be resumed, even
if it later ran on the forking thread; inherited
retirements are leaked without running a callback.  Where the thread-key
table is unavailable (an unverified target, over 4096 threads holding
reader slots at one time, or a key collision -- checked both when a
thread claims its entry and again in the handler, which keeps nothing if
two live entries hold the forking thread's key) the child keeps no read
sides and says so once in the
log.  A thread that finds its own key has MOVED since it registered says
so in that call rather than at the next fork, naming the key; the drift
cannot happen on any target libxtc has a key for.  A child thread that
synchronizes while still holding an inherited
read side waits forever, as it would in the parent.  See `xtc_rcu(3)`.
`test/m13/test_rcu` `/retire_async` (4 reader threads, 8,016 retirements,
some of whose callbacks retire again), `/retire_async_fork`,
`/concurrent_registration` and the
`/fork_*` cases test it.

## CHANGED (2.4): `xtc_rcu_domain_t`, a reclamation epoch per subsystem

One global epoch meant a writer waiting out a grace period waited for
*every* reader in the process: swapping one structure waited out a read
side held against an unrelated one, so with several live structures a
synchronous swap cost roughly the longest read side in flight anywhere
(davros report 21.8 point 3: swapping model A waited out model B's 5 ms
forward step).  `xtc_rcu_domain_create` and `xtc_rcu_domain_destroy`
(new in the XTC_2.4 node) make a domain with its own epoch, readers and
retirements, and the eight `_d` calls -- `xtc_rcu_read_lock_d`,
`_read_unlock_d`, `_retire_d`, `_retire_async_d`, `_synchronize_d` and
`_current_epoch_d` -- take one.  A writer on one domain never waits for
a reader of another.

Nothing already written changes: the global API is the default domain,
and a NULL domain *is* the default domain, so the global calls and the
`_d` calls are interchangeable on it.  The global read side does not get
slower either, which was the condition for building this: a reader that
stays on one domain hits a cached (domain, slot) pair, which is one
pointer compare and a not-taken branch, measured at +0.15 ns per
lock/unlock pair on a 96-thread x86-64 host with the two builds' ranges
overlapping.  A reader alternating between domains misses that cache and
walks its own slots; one holding read sides on several domains at once
needs a slot in each.

At most 64 domains exist at once, the default one included;
`xtc_rcu_domain_create` returns `XTC_E_AGAIN` above that.  The cap is
fixed because a `fork` child's handler has to reach every domain without
allocating, and it makes no call at all.

`xtc_rcu_domain_destroy` DRAINS rather than refusing: it runs grace
periods of its own and the free functions they release until the domain
has nothing pending, so a caller may `xtc_rcu_retire_async_d` and destroy
at once and the memory is gone when the call returns.  It refuses only
for a reader still inside (`XTC_E_STATE`), which it will not wait for
because that thread is unreachable and waiting would hang a teardown
path.  **After it returns `XTC_OK` the handle is dead and using it is
undefined**, and it fails silently: the storage is reused, so a later
create may hand the same value to another part of the program, and a read
side or retirement through the stale handle joins *that* domain.  Nothing
can diagnose it without an indirection on the read side's fast path.
`xtc_rcu_fini` refuses while a created domain is live -- it frees every
reader slot in the process -- and since it returns void it aborts naming
the count; destroy the domains first.

One reclaimer thread serves every domain in rotation.  A batch is freed
only after a grace period *of its own domain* that the reclaimer waited
out itself, and a domain whose readers never leave delays only its own
reclamation: the reclaimer gives up on a domain that will not drain once
another has work waiting, puts the batch back and moves on.  With nothing
else waiting it keeps waiting, so a writer behind a long reader still
costs no CPU.

`test/m13/test_rcu`'s sixteen `/domain_*` and `/fork_domain` cases cover
it (isolation, overlapping read sides on one thread, the 64-cap and
storage reuse, the reclaimer's rotation and starvation bound, destroy's
drain and refusal, and a kept read side on a non-default domain across
fork, a second fork and a destroyed loop); `test_sim_rcu`'s domain phase
proves both halves under DST -- a grace period of one domain neither
waits for nor frees under another's reader -- and catches planted bugs
180, 181 and 182.  See `xtc_rcu(3)`.

## CHANGED (2.4): `xtc_rcu_synchronize` sleeps behind a slow reader

On a thread, `xtc_rcu_synchronize` used to spin (`sched_yield`) for as
long as a reader held its read side, so a writer behind a reader in a
5 ms step burned a whole core for 5 ms (5.02 ms of CPU per call,
measured on a 48-core x86-64 host).  It now spins for 50 us and then
sleeps on a condition variable that the leaving reader signals, waking
every 1 ms to rescan in case a wakeup was missed: 0.08 ms of CPU per
call, and it returns 12 us (median) after the reader leaves, against
0.6 us when it spun.  The outermost `xtc_rcu_read_unlock` pays for the
handshake: a sequentially consistent store and two loads, about 6 ns per
lock and unlock pair on x86-64 (16 to 22 ns on one thread, 22 to 31 ns
on each of 32) and about 21 ns on a riscv64 core.  Only a reader the
writer waits for wakes it, so read sides that start during the grace
period cost nothing extra: with 16 threads running short read sides
beside one 5 ms reader, each kept 1.2 to 1.3 million sections a second
(1.3 to 1.4 million with no writer) and the writer used 6% of a core.
Fibers yield to their loop as before.  `test/m13/test_rcu`
`/synchronize_parks` (a 100 ms reader beside 8 threads of short read
sides; the writer must use less than a tenth of a core) uses about
0.4 ms of CPU; spinning used 99 ms.

## CHANGED (2.4): a restart backoff for a supervised child

`xtc_child_spec_t` gains `restart_delay_ns`, `restart_delay_max_ns` and
`restart_reset_ns` (appended; a spec built with the 2.2 size reads them
as 0, restart at once, as before).  A restart waits the delay, doubling
to the cap, and an incarnation that stayed up the reset time (default
the supervisor's period) starts over.  The wait is the timeout of the
supervisor's own mailbox receive, so it keeps serving the mailbox.  The
restart intensity counts the death when it happens; `one_for_all` and
`rest_for_one` take the group down at once and bring it back together
after the dead child's delay; a stop, a give-up or a drain cancels a
waiting restart, which is then not counted (a restart that waits for its
group's waiting member counts when it runs too, even for a child with no
delay of its own).  See *Restart backoff* in
`xtc_supervisor(3)`.  `test_sim_sup_backoff` runs it under DST (planted
bugs 94, no delay, and 95, no reset, caught on the first seed), and
`test/m10/test_sup` `/restart_backoff` on the real clock.

## CHANGED (2.4): a supervisor's restart counts leave out the restart it refuses

`xtc_sup_n_restarts` and `xtc_sup_child_restarts` counted every restart
decision, including the one that exceeded the restart intensity, so
after a give-up they read one more than the restarts that ran
(`max_restarts + 1` within the window).  A `*_restarts_total` metric
built on them read one high after every give-up.  They now count the
restarts the supervisor performs: a child that died 4 times in the
window under `max_restarts = 3` reads 3.  When a supervisor gives up is
unchanged, and matches OTP's `add_restart`.  2.1.x keeps the old count; its man
page says so.  `test/m10/test_app` `/hook_spec` (2 to 1),
`test/otp/test_otp_supervisor` `/hanging_restart_loop` (6 to 5, and the
bound tightened from at most `max_restarts + 2` to exactly
`max_restarts`), and `test_sim_sup_strategy`'s intensity scenario
("a give-up counted 3 restarts, want 2" on every seed before) fail on
the old count and pass on the new.

## CHANGED (2.4): an `xtc_xproc` child answers its parent, and a supervisor restarts it

`xtc_xproc` gave the parent a send and a monitor, so a consumer that
wanted to run a device driver in a child process (a driver crash or a GPU
hang then kills the child, not the server) had no way for the child to
send results or step completions back, and the child was not a supervised
child at all: no restart policy, no backoff (davros, report 21.5).  2.4
closes both halves, and nothing in `xtc_child_spec_t` changes shape for
it.

**Child-to-parent messages.**  `xtc_xproc_parent_send(msg, len)`, called
in the CHILD, sends a copied byte payload to the parent; any proc in the
child may call it (its senders take an `xtc_amutex`, so a sender that
parks on a full channel does not block the child's loop thread), and a
process that is not an xproc child gets `XTC_E_STATE`.
`xtc_xproc_recv_from(p, to, &from)`, called in the PARENT, names the proc
that receives this child's messages (`XTC_PID_NONE` is the calling proc)
and reports the pid they arrive FROM.  Each message arrives as an
ordinary `xtc_recv` message, so the receiver needs nothing new.  The
channel is the same socketpair (POSIX) or loopback pair (Windows) the
parent's `xtc_xproc_send` already uses: both are bidirectional and each
direction has one reader and one writer, so the two never interleave.

That `from` pid is the same one the child's DOWN comes from, and the
ordering follows from it rather than being hoped for: the internal shadow
proc whose exit already IS the child's DOWN does the relaying, so the
messages and the DOWN sit in one mailbox from one sender, every delivered
message is queued before the shadow exits, and **the DOWN is necessarily
last**.  A collector may stop at the DOWN without losing a result.  Tell
them apart the usual way: `xtc_down_decode_ex` accepts the DOWN and
rejects a child payload, and only the DOWN carries `XTC_MSG_SYS`
(`xtc_recv_match_ex`'s `xtc_msg_info_t`); no other proc has that pid, so
a child message is never confused with a third party's.  Back-pressure
reaches the CHILD: a delivery into a full mailbox WAITS for room rather
than dropping, which stops the shadow reading the channel, so the channel
fills and the child's next `parent_send` blocks in turn, nothing queues
without bound on the parent, and nothing is silently lost.  A receiver
that exits ends the relay and the rest is discarded; the child's DOWN
still reaches its monitors.  Call `xtc_xproc_recv_from` BEFORE
`xtc_xproc_monitor` or `_link`, since the shadow reads the channel and
its target must be fixed before it starts; afterwards, and on a second
call, it is `XTC_E_STATE`.  After the parent dies the channel closes, so
`xtc_xproc_parent_send` returns `XTC_E_INVAL` and the child's own pump
shuts the child down, which is the existing contract for a parent that
goes away.  `XTC_XPROC_MSG_MAX`, 1 MiB, bounds both directions: the
sender refuses a larger frame with `XTC_E_RANGE` (which
`xtc_xproc_send`, having had no cap before, now also answers) and the
reader ends the relay rather than allocating it.  The channel is a
control path; bulk data belongs in an `XTC_SLAB_SHARED_MEMORY` slab with
a message naming the offset.

**A child process as a supervised child.**  Name `xtc_xproc_child_body`
as an ordinary `xtc_child_spec_t`'s `fn` with an `xtc_xproc_sup_t`
(`entry`, an optional `name`, `arg` and `arg_len`, and a `recv_to`) as
its `arg`, and the supervised child IS a child process running that
registered entry.  The supervisor's whole policy then applies with
nothing added: PERMANENT or TRANSIENT, the restart intensity, and 2.4's
restart backoff.  A proc body rather than a new spec kind was the choice:
a kind would have meant a field in `xtc_child_spec_t`, which every
consumer already builds, a branch in the spawn path, and the supervisor
knowing what a process is, where the body needs none of that and the
backoff needed no work at all, since the thing it restarts is still a
proc.  The cost is one fiber per supervised process, standing in for it.
The body spawns the process, monitors it, and exits with the SAME reason
and kind the child did, so a child killed by a signal reaches the
supervisor as `XTC_DOWN_KIND_SIGNAL`, a nonzero exit as `_EXIT` with its
code, and a clean exit as `_CLEAN`, which is what a TRANSIENT spec needs
to leave a finished child alone and restart a crashed one (a body exiting
with its own status would make every clean child look like a failure).
Each restart spawns a fresh process.  A spawn that fails, or a malformed
`xtc_xproc_sup_t`, ends the incarnation with that error, so the retry
stays the supervisor's decision with its intensity and backoff, the same
contract `xtc_svr_child_main` has.  An `xtc_app` drain
(`XTC_APP_SHUTDOWN_MSG`) is forwarded to the process and the body keeps
waiting, so the drain crosses the process boundary, with
`xtc_xproc_destroy`'s bounded SIGTERM and SIGKILL as the backstop;
`recv_to` points the child's messages at a proc that outlives the
restarts, since each incarnation re-arms the relay, and `forward` (2.5,
above) passes the body's other messages on to the child.  A supervisor started
with `wait_children` waits for this child, which is up once its process
exists and is monitored.

One defect in the first cut of this work shows what the ordering above is
worth, and it is why the relay drains the channel before it reports the
exit.  Frames a child sent just before dying sit unread in the socket
buffer at the instant it dies, so the relay saw a readable channel and a
dead child together, reported the exit, and the frames went with the
channel: a 20-child probe lost 20 of 20 on FreeBSD 15.1 and 0 of 20 on
Linux, which is exactly the shape that matters (a worker that reports and
then crashes).  The drain terminates because the dead child held the only
other end.

`xtc_xproc_spawn` stays POSIX-only, as the pointer form must, but
everything built on `xtc_xproc_spawn_entry`, including both of these,
works on Windows too; the Windows shadow already woke on a 20 ms timeout
to re-check the child's exit latch, and its relay reads with a bounded
wait rather than parking, because the IOCP backend keeps one
registration per socket and a parent's send may be parked on the same
socket's writability.  The Windows halves are
compiled by the MSVC targets of the header gate but were NOT run on a
Windows host this round.  None of this surface is reachable by the
simulator, measured rather than assumed: under a simulator build
`xtc_xproc_spawn` is `XTC_E_NOSYS` (`xtc_osproc_spawn` refuses a control
socket there, the channel needing a real kernel socketpair), so the
relay, the drain, the back-pressure wait and the body's exit rule all sit
behind that refusal and there is no sim invariant a planted bug could
violate; the portable child-entry registry both platforms resolve a child
body through IS sim-reachable and unchanged.  Each behaviour is guarded
by a `test/m10/test_xproc` case instead, with a measured fail-before.
New symbols: `xtc_xproc_parent_send`, `xtc_xproc_recv_from`,
`xtc_xproc_child_body` (`XTC_2.4`); new struct `xtc_xproc_sup_t`.  See
`xtc_xproc(3)`.

## FIXED (2.4.0): ASan's poison outlived a contained fault, so the next call reported

After the fault guard returned control to a recovery frame, the fiber's
stack kept AddressSanitizer's redzone poison for every frame the
`siglongjmp` skipped, because those frames never ran their epilogues.  A
later write that ASan checks through a pointer it has no frame
description for (an intercepted `memcpy` or `memset`, a write through a
pointer the proc kept) then reported a stack-buffer-overflow that had not
happened, and a consumer skipped its three fault-recovery test cases
under ASan (davros, report 21.13, second bullet).

The report asked for `__asan_handle_no_return()` before the
`siglongjmp`, which cannot fix it: **ASan already calls it**, from its
own `siglongjmp` interceptor.  The problem is what it unpoisons.  On
POSIX it clears the alternate signal stack and the THREAD's stack, and a
fiber runs on an mmap'd stack of ours, which is neither, so the fiber's
shadow is left untouched.  On FreeBSD it does not even get that far: the
default thread stack is 512 MiB, past ASan's 64 MiB cleanup bound, so the
runtime declines and prints "ASan is ignoring requested
__asan_handle_no_return ... False positive error reports may follow".
That warning, from the runtime itself, is the defect.  It is not
FreeBSD-only either: the same 133 stale poisoned bytes are left on Linux,
which hides them only because an ordinary instrumented prologue rewrites
its own shadow.

`xtc_proc_recovery_arm()` now passes its result through an internal
landing function that, on the recovered path, unpoisons the fiber stack
from its low bound up to its own frame base: exactly the span the fault
skipped, leaving the landing frame's own live locals poisoned as they
should be.  It has to be a real call rather than inlined, since it reads
its own frame base as that boundary, and it is built without the
sanitizer so it does not re-poison what it clears.  Not in the signal
handler, which also knows the coroutine: `__asan_unpoison_memory_region`
takes ASan's locks and is not async-signal-safe, and the handler's
contract is that it does nothing but `siglongjmp`.  In a build without
ASan the function returns its argument, so a release binary is unchanged
byte for byte.  The new symbol lands under the existing
`__xtc_recovery_*` pattern in `dist/libxtc.map`, so no released version
node is edited; it has to be exported because the arm is a macro that
expands in consumer code.  `test/m8/test_proc`
`/fault_recovery_unpoisons` asserts no byte of the skipped window is
poisoned; it fails with 133 bytes on the pre-fix library and passes after
on both Linux (clang 18, -O0 through -O2) and FreeBSD 15.1 (clang 19).
It is an ASan-only case, and it SKIPs rather than lie when
`detect_stack_use_after_return` puts the frames on ASan's fake stacks.
See `xtc_proc(3)`.

## FIXED (2.4.0): a thread-exit destructor read its own thread's thread-local, which macOS frees first

Three of libxtc's thread-exit destructors read or wrote a `_Thread_local`
of the thread they were running for: the fiber stack pool's drain read
the pool and unmapped the addresses it found there, the slab's magazine
cleanup read the magazine array and freed the pointers it found there,
and the lock-manager's slot release, already fixed to READ its slot from
the key's value, still wrote the thread-local.  On macOS each was a
use-after-free at thread exit, because dyld frees a thread's
`_Thread_local` block in a pthread key destructor of its own, which can
run before libxtc's.  POSIX leaves the order undefined, and the platforms
disagree: glibc, musl, the BSDs and illumos keep the block until the
destructors finish, which is exactly why this class of bug ships, and on
Windows the keys map onto `FlsAlloc`, whose callback runs before the
thread's storage goes away.  A read gets a stale value rather than
crashing (the block is often not yet reused), so the symptom is a
plausible wrong answer: the lock-manager site, before its own earlier
fix, reclaimed a stale slot and exhausted the reader slots.

The stack pool and the magazine array now live on the heap, the
thread-local holding only their address, and each destructor gets that
address as its argument (the atexit record's arg, or the key's value) and
frees it.  The hot paths read one more pointer, and allocate on a
thread's first use.  The lock-manager write is simply gone; the thread is
exiting, so nothing read it.  No Linux test can show the fault, so
`test/dist/test_tls_dtor.sh` (in `make check`) is the guard instead: it
finds every destructor libxtc registers and fails when its body names a
thread-local declared in its file, which it does on the three sites
before this change and not after.  An LSan run of 160 threads that each
pool stacks and arm a magazine array before exiting reports no leak.
Found while checking report 25's closing note, which records the same
trap in the consumer's own code; the portable shape is in
`docs/libc-matrix.md`.  2.1.x carries the same three destructors.

## FIXED (2.4.0, 2.1.7): `xtc_rcu_synchronize` freed objects under readers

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

**What to do.**  Upgrade (2.4.0, or 2.1.7 on the LTS line).
Serializing every `xtc_rcu_synchronize` call behind one mutex avoids
the first two defects on older releases, but no workaround covers the
third.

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
and about 1.4 ns on aarch64 (12.4 to 13.8 ns).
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

## FIXED (2.3.0, 2.1.4): a user message shaped like a DOWN was taken for a death

**What it was.**  A DOWN, a link EXIT and a start acknowledgement are
mailbox messages with a public byte layout (`{'D', ref, pid, reason,
exit_kind}`, packed).  The library's own receivers of those messages
recognized them by their bytes alone, so any proc that could send to
them could fake one with an ordinary `xtc_send`:

* **A supervisor restarted a live child.**  One 30-byte message naming
  a running child, sent to its supervisor, made the supervisor record
  the child as dead, report it to `on_child_down` (2.2), and start a
  second copy while the first kept running.  Two copies of one supervised child
  then ran, each holding whatever that child owns (a listening socket,
  a registered name, a lock).
* **The registry reaper dropped a live name.**  The same message naming
  a running proc, sent to the reaper (`xtc_reg_reaper`, the app's
  registry), dropped every name that proc held with `XTC_REG_MONITOR`,
  so lookups of a live service failed.
* **A call ended early.**  `xtc_launch`, and in 2.2 `xtc_svr_call` and
  `xtc_fsm_call`, monitor their target and wait for its DOWN in the
  caller's mailbox, matched by the monitor reference.  References are a
  process-wide counter, so a message in the caller's mailbox with the
  right reference in bytes 1 to 8 ended the call with `XTC_E_NOTFOUND`
  as if the server had died.

No message from outside the process could do this; it took a send from
code in the same process.  A program whose procs send only their own
message formats, none starting with `'D'`, was not affected by
accident, but a protocol whose messages start with `'D'` (a "data" tag,
a "delete" verb) and that sends them to a supervisor or the reaper was.

**Fix.**  The library's receivers act only on messages the library sent:
the mailbox marks each DOWN, link EXIT, ROOM and start acknowledgement
when it is queued, and the supervisor's main loop, its start and
killed-child waits, the registry reaper, the svr and fsm call waits and
`xtc_launch` check that mark.  An ordinary message with the same bytes
is handled as an ordinary message (a supervisor and the reaper drop it).
`test/m10/test_sup.c` `/forged_down_ignored` sends one forged DOWN to a
supervisor and one to the reaper; before the fix the child starts
twice and the name is gone.  `test_sim_forged_down` sends seeded bursts
of them across three loops while one child crashes for real; planted
bugs 77 and 78 take the forged ones again and are caught on every seed.

## CHANGED (2.4): batch charge changes from another thread

`xtc_batch_recharge` and `xtc_batch_preempt` work only on the group's
owner loop, so an engine that plans each step on a device thread could
not grow a member's charge or preempt one while the previous step ran.
`xtc_batch_change_mt(g, changes, n)` queues recharges and preempts from
any loop or a plain thread on the group's cross-loop ring (an async group
with `mt_queue_cap > 0`), as one record: the driver applies them
together, in vector order, before the running op's collect or at the next
boundary, in ring order with `submit_mt`, `cancel_mt` and `resume_mt`.
`xtc_batch_recharge_mt` and `xtc_batch_preempt_mt` are the one-change
forms.  A preempt releases the units at once, also while the member's op
runs (the member waits again after its collect, unless the collect ends
it), so "preempt V, recharge A" in one vector grows A.  A growth that
does not fit is reported to the new optional
`xtc_batch_async_opts_t.charge_refused` callback on the driver; recharge
changes need it.  A change for a member that ended or was cancelled is
discarded.  `xtc_batch_async_opts_t` grows from 88 to 96 bytes (a
2.3-sized struct is still accepted).  A recharge_mt from a plain thread
costs 160 to 320 ns, against 28 ns for the owner-loop recharge (see
xtc_batch(3) CROSS-LOOP CHARGE CHANGES).  While an op runs a change
wakes nobody until half the control records are out, so it may wait for
that op's completion (bounded by the op, or `exec_timeout_ns`); an idle
group applies it at once.  `XTC_E_AGAIN` means the control records are
out and clears while a FUTURE or FENCE op runs, and when the closure
returns for a BLOCKING one: back off and retry (sleep for tens of
microseconds, `xtc_proc_sleep` on a fiber, `nanosleep` on a plain
thread; `xtc_yield` and `sched_yield` return at once where nothing else
waits to run), never spin, which cuts the driver's throughput by 100 to
600 times.  xtc_batch(3) also documents how
to charge shared units (SHARED UNITS) and multi-stage steps
(MULTI-STAGE OPERATIONS).  New symbols: `xtc_batch_change_mt`,
`xtc_batch_recharge_mt`, `xtc_batch_preempt_mt` (`XTC_2.4`).

## CHANGED (2.3): a receive mark, so a reply wait does not scan the backlog

A selective receive tests every queued message before it waits, so a
proc with N unrelated messages queued paid N predicate calls for every
reply it waited for.  `xtc_recv_mark(&mark)` records the position of the
last message that has arrived, and `xtc_recv_match_since(mark, fn, user,
&m, &n, timeout_ns)` is `xtc_recv_match` that starts after it: take the
mark, send the request, wait with the mark.  Messages it skips stay
queued.  A proc has one mark; a stale mark (a later one replaced it) or
0 walks the whole queue, never skipping a message.  One request-reply
with a backlog of 100,000 unrelated messages took 1.42 ms with
`xtc_recv_match` and 626 ns with the mark (two procs on one loop,
median of 5 interleaved runs on a shared 48-core x86-64 host,
2026-11-18; the full table is in commit 3e4e5feb).  New symbols:
`xtc_recv_mark`, `xtc_recv_match_since` (`XTC_2.3`).  See xtc_proc(3)
"Receive marks".

## CHANGED (2.3): a selective receive that sees the sender and system messages

An `xtc_match_fn` sees only the payload, so it could not select by
sender, and it could not tell a DOWN the library sent from a peer's
message with the same bytes: `xtc_down_decode_ex` decodes any payload of
the right shape.  `xtc_recv_match_ex(mark, fn, user, &m, &n, &info,
timeout_ns)` takes an `xtc_match_ex_fn`, which is shown an
`xtc_msg_info_t` with the sender's pid and `XTC_MSG_SYS` (set only on a
DOWN, link EXIT, ROOM or start acknowledgement the library sent), and
reports both for the message it takes.  A message is a DOWN when
`xtc_down_decode_ex` accepts it and `XTC_MSG_SYS` is set.  It starts
after a receive mark as `xtc_recv_match_since` does.  `xtc_recv_match`
is unchanged.  New symbol: `xtc_recv_match_ex` (`XTC_2.3`), new type
`xtc_msg_info_t`.  See xtc_proc(3) "Seeing the sender and system
messages".

## FIXED (2.3.0): a failed sqlxtc statement could leave some of its rows committed

An autocommit UPDATE, DELETE, INSERT ... SELECT or multi-row INSERT
VALUES committed each row on its own.  A failure partway (a page read
error, a UNIQUE violation met by a later row, a row too large) left the
earlier rows committed while the client was told the statement failed,
so a client that retried applied it twice; a kill of the connection let
the whole statement commit for a connection that never heard back.  Two
such UPDATEs racing on one table left part of a statement reported as
failed applied.  2.3.0 runs a multi-row autocommit statement as an
implicit transaction that commits all of its rows or none, and a
one-row statement commits nothing when one of its reads failed (a
correlated subquery) or a kill is pending.  An INSERT that loses a key
race to another session still reports `UNIQUE constraint failed`: the
statement re-runs, and its key check finds the key.  An UPDATE, DELETE,
INSERT ... SELECT or INSERT VALUES over the 100,000-row limit fails
with `too many rows: ... the limit for one statement` (it said
`unsupported SQL (native engine)`, or nothing; INSERT VALUES had no
limit).  `examples/06_sqlxtc/test_stmt_atomic`, `test_insert_race` and
`test_crash_oracle`, and the DST tier `test_sim_sqlxtc_uniq` (planted
bug 87), check the behaviour, which 2.2.0 gets wrong; the tests
themselves do not build against 2.2.0, since the read-fault hooks they
arm are newer.  The commit costs one fsync only while the statement's
buffered rows stay under 256 KiB; past that each spilled row waits for
its own fsync.

## FIXED (2.3.0, 2.1.4): sqlxtc indexes missed long keys, and UNIQUE let them repeat

An index key longer than one B-tree key (497 bytes on 4 KiB pages; a
TEXT value of about 490 bytes) got no index entry, at INSERT, UPDATE,
CREATE INDEX or a rebuild.  A UNIQUE column then accepted two identical
long values (the probe for the duplicate failed and its error read as
"no duplicate"), CREATE UNIQUE INDEX over two such values succeeded,
and a query through a plain index did not return the row.  Base rows
were never lost.  2.3.0 stores a long key as its first 476 bytes plus a
keyed hash of the whole key and checks every match against the row, so
every row is indexed and UNIQUE holds at any length; a UNIQUE probe that
cannot finish (a page read error) now fails the statement with "index
error: cannot check UNIQUE t.c: ...".  The index format moves from 2 to
3: a
store closed cleanly by 2.2.0 rebuilds its indexes once at the first
2.3.0 open.  `examples/06_sqlxtc/test_uniq_long` and the DST tier
`test_sim_sqlxtc_uniq` (planted bugs 72 and 73) fail on 2.2.0.

## FIXED (2.3.0, 2.1.4): a receive that ran out of memory reordered the mailbox

When a receive cannot allocate the caller's copy of an inline payload
(256 bytes or less) it returns `XTC_E_NOMEM` and puts the message back.
It put it back at the head of the save queue, so the next plain
`xtc_recv` returned it ahead of messages that arrived before it: queue
a, b, c, fail the copy of c, and the receives then returned c, a, b.
2.3.0 puts it back where it was in arrival order; the caller still sees
`XTC_E_NOMEM` and can retry.  `test/m8/test_proc.c`
`/recv_nomem_keeps_order` fails on 2.2.0.

## FIXED (2.3.0, 2.1.4): a NOCONNECTION DOWN decoded as signal 4

An `xtc_xproc` shadow proc whose child's wait status is neither an exit
nor a signal ends with kind `XTC_DOWN_KIND_NOCONNECTION`.
`xtc_down_decode_ex` had no case for that kind's byte and read the DOWN
as `XTC_DOWN_KIND_SIGNAL` with signal 4, so a monitor saw "killed by
SIGILL".  It now decodes as NOCONNECTION, for a DOWN and a link EXIT;
the wire format does not change.  `xtc_down_decode` still returns only
the reason.  `test/m8/test_proc.c` `/down_decode_noconnection` fails on
2.2.0.

## CHANGED (2.3): an `xtc_xproc` child whose fate is unknowable reports NOCONNECTION

When the shadow proc of an `xtc_xproc` child cannot wait for the child
(`xtc_osproc_wait` fails), its DOWN and link EXIT used to carry kind
`XTC_DOWN_KIND_EXIT` with exit code 4.  They now carry kind
`XTC_DOWN_KIND_NOCONNECTION`.  On Windows the shadow had no such path:
when the child's exit code cannot be read it now reports NOCONNECTION
instead of an exit code, and when the wait for the child cannot be
registered `xtc_xproc_monitor` and `xtc_xproc_link` no longer return
`XTC_E_IO` with the shadow parked forever; they succeed and the shadow
reports NOCONNECTION.
`test/m10/test_xproc.c` `/wait_fail_noconnection` (injection point
`xproc.shadow.wait_fail`) fails on 2.2.0 with kind EXIT.

## CHANGED (2.3): the library's receivers ignore user messages shaped like a DOWN

A supervisor, the registry reaper, the `xtc_svr_call` and `xtc_fsm_call`
waits and `xtc_launch` act only on DOWN, link EXIT and start
acknowledgement messages the library sent (see the FIXED entry above).
A user message with the same bytes is handled as an ordinary message: a
supervisor and the reaper drop it, a call's wait leaves it queued.  A
program that sent its own DOWN-shaped messages to a supervisor to make
it restart a child no longer can; use `xtc_exit_pid` on the child.

## CHANGED (2.2): one name per verb; the old names still work until 3.0

2.2 renames part of the API so that one verb has one meaning:
`create`/`destroy` for a handle the library allocates (`xtc_loop_init`
is now `xtc_loop_create`, `xtc_exec_init(&e, n)` is
`xtc_exec_create(&opts, &e)`), `shutdown` for closing a channel, gate or
batch to new work, `put`/`get`/`del` for the registry (seven verbs
before), `_INIT` for every initializer macro, `_fn` for callback types,
`xtc_coro_spawn`/`xtc_coro_join` for `xtc_async`/`xtc_await`,
`xtc_xproc_*` for the cross-process calls, `xtc_runtime_set_<k>` and
`_get_<k>` pairs for the process knobs, prefixed constants and a
typedef for every public enum, and `_thrd_` on the two calls that
block an OS thread and have a fiber twin (`xtc_thrd_rwlock_*`,
`xtc_thrd_sleep_ns`).  [Deprecations]({{ '/reference/deprecations/' |
relative_url }}) lists every old name with its replacement: 64
functions, 6 macros, 4 types, 4 enumerators, and 4 frozen lock-layer
aliases.

Nothing a 2.1 binary uses went away.  Each old function is still
exported at `XTC_2.0`, as a wrapper that calls the new one (the new
names are `XTC_2.2` symbols; abidiff against 2.1.2 reports 0 functions
removed, 101 added), so a binary built against 2.1 runs on 2.2 without a
rebuild.  A rebuild warns: the old declarations carry
`XTC_DEPRECATED` (`-Wdeprecated-declarations` on gcc and clang, C4996
on MSVC), and `XTC_NO_DEPRECATION_WARNINGS` silences that while a code
base migrates.  An old `*_fini` keeps its `int` result
(`XTC_E_INVAL` for NULL); the new `*_destroy` returns `void`.  Where an
old name kept a different error code (`xtc_reg_register` reports a
taken name as `XTC_E_INVAL`, `xtc_reg_put` as `XTC_E_EXIST`), the
table says so.  3.0 removes every old name, then gives the
`xtc_rwlock` name to the fiber-parking `xtc_arwlock`.

libxtc's own build, tests and examples compile with
`-Werror=deprecated-declarations`, so none of them uses an old name;
`test/abi/test_deprecated_bridge` calls each old name once, and
`test/dist/test_deprecated.sh` checks that every table row warns.

## CHANGED (2.2): `xtc_logf`, a typed log call

`xtc_logf(lvl, "loop {} drained {} bytes", id, n)` (and `xtc_logf_to`
for a given logger) formats each `{}` from its argument's type, picked
by `_Generic`: every integer type, `size_t` and `int64_t` included,
pointers, strings, `double` and `bool`, with no `PRIu64`.  `{:x}`,
`{:08x}` and `{:.3}` set the base, width and precision.  A call takes
at most 16 arguments; a count that does not match the placeholders
writes the record with a marker in front (`[xtc_logf: 2 args, 3 {}]`),
never undefined behaviour.  It is C only: the macros are not defined in
a C++ translation unit, which can call `xtc_logf_impl` itself.  New
symbol: `xtc_logf_impl` (`XTC_2.2`).  See xtc_log(3).

## CHANGED (2.2): C++ code includes the headers and links; libxtc stays C

libxtc is a C11 library.  What a C++ program gets is coexistence: every
installed header has `extern "C"` and compiles in a C++ translation
unit, and the program links.  Through 2.1.2, 52 of the installed
headers declared their functions without `extern "C"`, so a C++ caller
of almost any function failed to link.  `xtc_atomic.h` and
`xtc_compiler.h` (2.2, `xtc_atomic_<op>_<type>` on plain storage and
the compiler directives) are C only and expand to nothing in C++; the
library and its headers no longer use C11 `_Atomic`, so `xtc_res.h`,
`xtc_lwlock.h` and the headers that include them compile with g++ too
(the layout of `xtc_lwlock_t` and `xtc_res_t` is unchanged).  There is
no C++ API: no overloads, no templates.  `test/dist/test_header_cxx.sh`
(in `make check`) compiles every installed header as C++98, C++11 and
C++20 with g++ and clang++, and links a C++ program that takes the
address of every declared function.

## CHANGED (2.2): batch groups on a running loop; variable charge and preemption

A batch group can now be created on a loop that is running, from code
on that loop: `xtc_batch_create` and `xtc_batch_create_async` returned
`XTC_E_AGAIN` once the loop had run.  A group a process creates that way
belongs to it, and the owner's exit (return, `xtc_exit_self`, a kill, a
contained fault) closes the group with `XTC_BATCH_CANCEL`, so a
supervised engine that restarts destroys the group its predecessor left
and creates its own.  `xtc_batch_recharge` grows or shrinks a member's
reservation (growth only into free units, else `XTC_E_AGAIN`), and
`xtc_batch_preempt` takes an admitted member back, freeing its units at
once and putting it first in the waiting list with its handle.
`xtc_batch_stats_t` gained `preemptions`, and
`xtc_batch_async_stats_t` gained `busy_ns` and `idle_with_work_ns` (a
2.1-sized struct of either is still accepted).  A group
created before the first run behaves as before; FIFO admission is
unchanged.  See `xtc_batch(3)` RUN-TIME CREATION and VARIABLE CHARGE AND
PREEMPTION.

## CHANGED (2.2): waiting for mailbox room and for a name; `xtc_demonitor`

New in `XTC_2.2`:

- `xtc_send_wait(to, data, size, timeout_ns)` waits for room in a full
  mailbox instead of returning `XTC_E_AGAIN`; from a proc it parks the
  fiber, from a plain thread it blocks the thread.  `xtc_send_notify`
  asks for one ROOM message (`xtc_room_decode`) when there is room, or
  when the receiver exits.  A mailbox has room when it holds at most
  half its cap.
- `xtc_reg_whereis_wait(r, name, not_pid, timeout_ns, &pid)` returns a
  live holder of a name other than `not_pid`, waiting for a
  registration, and `xtc_reg_send_wait` sends to whichever incarnation
  holds the name.  A supervisor registers each child's
  `xtc_child_spec_t.reg_name` itself (in `xtc_sup_opts_t.registry`)
  and removes it when the child dies.
- `xtc_demonitor(ref, flags)` turns a monitor off; with
  `XTC_DEMONITOR_FLUSH` it also removes a DOWN for that monitor already
  in the mailbox.
- `xtc_app_supervisor(app)` and `xtc_sup_child_restarts(sup, index,
  &n)` read an app's root supervisor and a child's restart count.

## FIXED (2.2): a fault guard and a crash handler installed together overwrote each other

`xtc_fault_guard_install` and `xtc_crash_handler_install` each set the
SIGSEGV, SIGBUS, SIGFPE and SIGILL handlers over whatever was there, so
the one called last won: with the crash handler last a fault in a proc
was not contained, and with the guard last a fault it cannot contain
(a plain thread, a critical section, a stack overflow) died with no
dump.  The guard also replaced the thread's alternate signal stack,
which made AddressSanitizer abort at thread exit.  Now the guard hands a
fault it cannot contain to the action it displaced (an application's
handler, a sanitizer's, or the crash handler, installed before or after
it), then dies with the default action so a core is still written, and
it keeps a thread's own alternate stack.  `/dump/guard_and_crash_handler`
(`test/m12/test_dump`) and `/m8/proc/fault_guard_altstack` fail on 2.1.2
and pass on 2.2.

## FIXED (2.2): finalizing a loop freed fibers parked in `xtc_blocking_run`

`xtc_blocking_run` keeps its work item on the parked fiber's stack; the
pool worker writes the result there and wakes the fiber when `fn`
returns.  `xtc_loop_destroy` (then `xtc_loop_fini`, and so the executor
and app teardown) freed every fiber still on the loop without looking
at the pool, so the result store and the wake of a fiber parked in
`xtc_blocking_run` landed in freed memory.  The teardown now waits until
no fiber of the loop is parked on the pool, so it takes as long as the
loop's longest offload; nothing is cancelled.
`/m9/blocking/loop_fini_waits` fails on 2.1.2 and passes on 2.2.

## FIXED (2.2): smaller contract fixes

- A socket tracked with `xtc_proc_recovery_track_fd` kept its
  `XTC_RES_FDS` unit when the recovery registry closed it, so a server
  capped at N connections lost a slot per faulted request; it is now
  closed with `xtc_net_close`, which refunds the unit
  (`/m7/res_meter/net_recovery_close`).
- The memory-pressure listener (`xtc_slab_pressure_create`, formerly
  `xtc_slab_pressure_listen`) registered a 1 s PSI window, which the
  kernel refuses to an unprivileged process, and every failure read as
  `XTC_E_NOSYS`.  The trigger is now 150 ms in a 2 s window, the
  process's own cgroup `memory.pressure` is tried first, and a refused
  trigger is `XTC_E_INVAL`, an unopenable file `XTC_E_IO`
  (`/m11/slab/pressure_listen_ex_stop`).
- Stack reclaim never fired under AddressSanitizer: it took a local's
  address as the stack pointer, and ASan moves locals to a heap fake
  stack.  It now uses its own frame's address
  (`/m14/stack_reclaim/reclaim_correct`).
- A killed `xtc_fsm` (or one whose `event()` exits, or that faults)
  leaked its run state and postponed events; they are freed from an
  at-exit hook (`/m10.5/fsm/fsm_killed_frees`).
- A timer still armed when `xtc_tnt` stops is freed (32 bytes leaked
  per pending timer).
- The MinGW-w64 build compiles again (`os_thread.c` lacked
  `<windows.h>`).

## CHANGED (2.2): a DOWN says how the process really ended

Four classification defects, each with a test that failed before:

* A contained fault inside a user recovery frame (`xtc_proc_recovery_arm`
  returned the signal, the proc cleaned up and called `xtc_exit_self`)
  reported `XTC_DOWN_KIND_EXIT` with the code it passed -- a crash read as
  an exit.  It now reports `XTC_DOWN_KIND_SIGNAL` with the fault's signal,
  whatever code it passes (the DOWN carries one int, so the signal
  replaces that code).  Re-arming the frame means the proc recovered and
  carries on; its later exit is classified as usual.  Consequence: a
  TRANSIENT child that recovers and exits 0 is now restarted.
* `xtc_exit_self(-1)` reported CLEAN, and `xtc_exit_pid(p, -1)` returned
  `XTC_OK` and killed nothing: the reason was stored as `reason + 1`, so -1
  meant "no kill".  Every int is now a deliverable reason.
* A kill is now `XTC_DOWN_KIND_KILLED` (5, appended), with the kill reason
  in `exit_code`; it was `EXIT`, indistinguishable from `xtc_exit_self` of
  the same code.  Supervisor kills (stop, group restart) and link kills
  are KILLED too.  A consumer that tested `kind == EXIT` for a kill now
  sees KILLED; a `switch` over the kind needs a `default`.
* An `xtc_svr` whose `init` fails (and an `xtc_fsm` whose first `enter`
  fails) ended with a normal return, a CLEAN DOWN: the failure was
  invisible to a monitor.  It now exits `EXIT(rc)`.  Consequence: a
  TRANSIENT supervised server with a failing init is restarted (bounded
  by the restart intensity).

The legacy `xtc_down_decode` `reason` is unchanged except for the first
item (the signal instead of the passed code) and the second (-1 is now -1).

## CHANGED (2.2): supervisors report child exits; registry entries carry a value

`xtc_sup_opts_t.on_child_down` (appended) is called on the supervisor's
fiber for every child DOWN, fully classified, before the restart decision
-- including the siblings a one_for_all / rest_for_one restart kills and
the children a stop kills.  Before 2.2 a killed sibling's DOWN matched no
live child and was dropped.  `xtc_sup_add_child` from the supervisor's own
fiber now returns `XTC_E_STATE` at once instead of waiting 5 s.  A
supervisor with zero initial children is supported (the man page said it
was not).

`xtc_reg_put` registers name -> (pid, value); `xtc_reg_visit` hands each
entry's value to a callback under the registry lock, so a value removed
before it is freed cannot be freed mid-call.  New error codes
`XTC_E_EXIST` (-13) and `XTC_E_STATE` (-14).

## CHANGED (2.2): `xtc_tnt_spec_t` is size-first

`xtc_tnt_spec_t` now starts with `size_t size`, like every other
caller-allocated struct (2.0 entry below).  Initialize it with
`XTC_TNT_SPEC_INIT` or a designated initializer that sets `.size =
sizeof(xtc_tnt_spec_t)`; a zeroed spec (`memset`, `= { 0 }`) is refused
with `XTC_E_INVAL`.  `xtc_tnt_run` (formerly `xtc_tnt_start`) reads no
further than `.size` (a
field past it is 0) and keeps its own copy of the spec, so the caller's
struct need not outlive the call; the `types` table is still borrowed for
the whole run.  On x86-64 the struct is 56 bytes (40 in 2.1, which had no
`spin_ns`), and every 2.1 field moved by 8.

Why: 2.2 also appended `spin_ns`, and the spec had no size field, so a 2.2
library would have read `spin_ns` past the end of a spec compiled against
2.1's header.  This is a layout change in a minor release, allowed only
because `xtc_tnt.h` is in the experimental tier (`docs/abi-stability.md`):
a caller rebuilt against 2.2 is fine, a 2.1 binary that uses `xtc_tnt` is
not and must be rebuilt.  `test/abi/test_abi_sized` checks size 0, a spec
that ends at `boot_type` (`spin_ns` reads as 0), and a nonzero `spin_ns`
past `.size` (ignored).

## CHANGED (2.2): a single-loop `xtc_app_run` returns when the root supervisor exits

`xtc_app.h` said `xtc_app_run` runs "until the supervisor exits".  A
multi-loop app did; a single-loop app ran its loop until no task was
alive, so any other parked proc (a registry reaper spawned by hand, as
`xtc_reg.h` advised, or a background ticker) kept `xtc_app_run` from
returning forever after `xtc_app_stop` or a restart-intensity give-up.
Now the root supervisor's exit stops an owned loop that `xtc_app_run` is
driving.  A borrowed loop (`xtc_app_opts_t.loop`) is left alone, as
before.  Consequence: a proc the embedder spawned on an owned app loop no
longer keeps the run going after the supervisor has gone; it is torn down
with the loop at `xtc_app_destroy`.

`xtc_app_start` also spawns the registry's reaper on the app's loop, so
`xtc_reg_put(..., XTC_REG_MONITOR)` on `xtc_app_registry(app)` drops a
dead pid's names with no setup.  An embedder that spawns its own reaper
for the app registry may keep it (the second reaper takes over
enrollment) or delete it.

## CHANGED (2.2): `xtc_svr_call` and `xtc_fsm_call` monitor the target

Both now hold a monitor of the server (machine) for the duration of an
in-proc call and turn it off with `xtc_demonitor(ref,
XTC_DEMONITOR_FLUSH)` before they return, so a dead target fails the call
at once with `XTC_E_NOTFOUND`.  Before, `xtc_svr_call` polled the
server's liveness every 25 ms, and `xtc_fsm_call` had no liveness check
and waited out its whole timeout (forever with -1).  A finished call
leaves no monitor and no DOWN in the caller's mailbox.  An off-proc
(plain thread) `xtc_svr_call` is woken by the server's exit instead of
the poll.  Consequence: a caller that counted on the timeout to learn
that the target died now gets `XTC_E_NOTFOUND` sooner; one with an abort
token still sees the token polled every 25 ms.

## CHANGED (2.2): an app's `on_child_down` sees the caller's spec

`xtc_app_start` wraps each child's `fn` and `arg` in the app's drain
trampoline.  An `on_child_down` hook set through `xtc_app_opts_t.sup`
was handed the wrapped spec: `spec->fn` was the trampoline and
`spec->arg` an internal pointer, not the identity the caller gave the
child.  It now gets the caller's own spec.  A dynamic child
(`xtc_sup_add_child`) was never wrapped and is unchanged.

## CHANGED (2.2): `xtc_net_listen` accepts port 0

Port 0 is passed to `bind(2)`, so the kernel picks a free port, which
the caller reads back with `getsockname(2)`.  Before, port 0 was
`XTC_E_INVAL` (while `xtc_net_udp_socket` already accepted it).
Negative ports and ports above 65535 are still `XTC_E_INVAL`;
`xtc_net_dial` still requires a real port.

## CHANGED (2.2): child specs and server, machine and supervisor options grew

Fields appended to size-first structs, so a caller built against 2.1
keeps working (the fields past its `.size` read as their defaults):

* `xtc_child_spec_t`: `mailbox_watermark_fn`, `mailbox_watermark_user`,
  `sched_class`, `reg_name`, `mailbox_watermark_pct`, `migratable`,
  `stack_size` (56 -> 104 bytes on LP64), applied to every incarnation
  of the child.
* `xtc_svr_opts_t`: the same proc knobs (`sched_class` and the
  watermark fields) and `wait_init` (24 -> 56 bytes).
* `xtc_fsm_opts_t`: `wait_init` (24 -> 32 bytes).
* `xtc_sup_opts_t`: `registry` (for `reg_name`) and `wait_children`,
  after 2.2's `on_child_down` (40 -> 72 bytes over 2.1).

`wait_init` and `wait_children` make the start synchronous: the start
returns init's code (the first child's failure) and must be called from
a proc or from a thread while another thread runs the loop, else
`XTC_E_STATE`.  Left 0 the start is asynchronous, as before.  New
`xtc_svr_child_main` and `xtc_sup_child_main` (symbol version `XTC_2.2`)
run a server or a nested supervisor as a supervised child.

## CHANGED (2.2): the simulator is an installed, experimental API

`xtc_sim.h` is installed, in the experimental tier, so an application can
write deterministic simulation tests against an installed libxtc.  A
library configured `--with-io-backend=sim` installs as `libxtc-sim.a`
with `xtc-sim.pc`, beside the native `libxtc.a` in the same prefix; link
a DST test with `pkg-config --static --libs xtc-sim`.  The header now
holds only the application-facing API; the hooks the runtime itself
calls (`__xtc_sim_rng_range`, `__xtc_sim_active`, the I/O-fault draws)
moved to an internal header and are no longer declared to consumers.
New: `xtc_sim_active()`, `xtc_sim_rand(bound)` (the application
stream), `xtc_sim_fd_ready_at(fd, due_ns, revents)` (a simulated
device's fence fd becomes ready at a virtual time),
`xtc_sim_external_begin` / `_complete` (a completion an OS thread
produces is delivered at a seeded virtual time), and `XTC_DST_BUG(n)`
for an application's planted bugs.  See `xtc_sim(3)`.

Behaviour change: `xtc_sim_exec_run` on a library that was not built
`--with-io-backend=sim` returns `XTC_E_NOSYS` and runs nothing.  It used
to step the loops over the native backend and return `XTC_OK`, a run
that was neither deterministic nor sure to return (a native poll can
block), reported as a replay.  The converse: on a sim build,
`xtc_loop_run` and `xtc_exec_run` outside a simulation run return
`XTC_E_STATE` and say why on stderr once.  The sim backend has no kernel
poller, so such a loop used to spin a core forever on any real fd (the
TCP echo snippet ran until killed).

## CHANGED (2.2): `XTC_WAIT_FD_ONLY`, and library fd waits no longer wake for mail

`xtc_proc_wait_fd(fd, interest | XTC_WAIT_FD_ONLY, ...)` waits on the fd
and the timeout only: it parks whatever the mailbox holds, a message
does not end it, and `XTC_WAIT_MAILBOX` is never reported.  A kill and
`xtc_proc_wake` still end it.  Without the flag the wait returns at once
while mail is queued, so a proc finishing a write to a slow client while
peers send it messages spun (4.5 million returns in 200 ms, measured).

The library's own fd waits that are not receives had the same defect
and now use the flag: with one unread message in the caller's mailbox,
`xtc_net_send_frame` (and `_framev`, `_recv_frame`) to a slow peer on the
same loop hung the loop, `xtc_osproc_wait` spun for the child's
lifetime, and `xtc_accel_wait_fence` (and the batch FENCE kind) polled
every 50 us to 1 ms.  Each now parks; the mail stays queued for the
caller.

## FIXED (2.2): xtc_exec_run could fail to return after the last task finished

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

## FIXED (2.2): a pid did not cross from one xtc_exec to another

**What it was.**  A pid named its loop by the executor slot (`loop_id` =
slot + 1, 0 for every standalone loop), not by a process-wide id.  A
proc on one `xtc_exec` that sent to a pid minted on a second `xtc_exec`
reached the proc in the same slot of its OWN exec: `xtc_send` returned
`XTC_OK` and the message went to the wrong process.  Two standalone
loops collided the same way on `loop_id` 0.  `xtc_tnt_start` runs its
shards on an exec of its own, so a program with tnt and its own exec of
procs had two.  `test/concurrency/test_pid_xexec` (two execs of two
loops and two standalone loops, every proc sending to every other) on
2.2 before the fix: 18 of 30 messages reached the wrong proc, and after
one exec and one standalone loop were finalized, 2 of 6 sends to their
dead pids were accepted and delivered to the new loops' procs.

**Fix.**  `loop_id` is the loop's process-wide id: every
`xtc_loop_create`, on an executor or standalone, takes the next id from a
counter that starts at 1 and never reuses one, and a send resolves the
pid through a lock-free hash of the registered loops keyed by that id.
A pid names one proc from any loop of any exec, and a pid of a
finalized loop names none: a send to it fails as for any dead pid,
never reaches a later loop.  (The deterministic-simulation build
restarts the ids at 1 whenever no loop is alive, so the pids of a sim
run depend only on its seed.)  The pid layout is unchanged (16 bytes, the
same three fields), so there is no ABI change.  The same test passes
(30 of 30 delivered, 0 of 6 dead sends accepted);
`test/sim/test_sim_pid_xexec` checks it under DST and catches planted
bug 30, which restores the old minting.  Commit "proc: a pid names its
loop by a process-wide id, not the exec slot".

**What changed for consumers.**  `loop_id` values are no longer small
executor indices: the first loop a process creates is 1, the next 2,
and so on, whatever executor they belong to.  The same id is
`xtc_loop_info.loop_id` (`xtc_inspect_loops`), the `loop_id` of loop
events in `xtc_tail` traces (an executor loop reported its 0-based slot,
and a standalone loop `XTC_TAIL_LOOP_NONE`, through 2.1), and the `loop`
argument of the USDT probes (the executor index, or -1, through 2.1).
A pid no longer says which executor slot its proc lives on; code that
read the slot out of `loop_id` must record it (a proc can read its own
with `xtc_exec_loop_id()`).  `xtc_sim_partition_set` is still keyed by
executor slot + 1.  4,294,967,293 loop inits exhaust the
ids; `xtc_loop_create` then fails with `XTC_E_RESOURCE`.  The
standalone-loop workaround (`examples/16_l2book`) is no longer needed.

## FIXED (2.2): a cross-shard xtc_tnt_send could lose messages

**What it was.**  An `xtc_tnt_send` to an Isolate on another shard
appended to that Isolate's mailbox from the sender's thread.  The
mailbox is plain state owned by the target shard, so the append raced
the target's own dispatch.  With two shards each flooding a sink on the
other, 1552 of 400,000 messages vanished and the run never reached its
end; ThreadSanitizer reported 11 races in `xtc_tnt_deliver` against
`shard_tick`.  Every send also allocated its envelope.

**Fix.**  A cross-shard message goes into a single-producer,
single-consumer ring for its (source shard, destination shard) pair, and
the destination moves it into the mailbox at the top of its own tick.
Order is kept per (sender shard, receiver), a full ring is reported as
`XTC_TNT_SEND_MAILBOX_FULL` like a full mailbox, and a busy destination
costs its senders no system call (a sender writes the wake byte only to a
shard that announced it is parking).  Envelopes are reused from a
per-shard free list.  The new `xtc_tnt_send_from` (symbol version
`XTC_2.2`) is the thread-safe send for code outside a handler.
`test/tnt/test_tnt_xshard` accounts for every message (delivered plus
reported dropped equals sent, per-pair FIFO): 2.1.1 times out with
199,513 of 400,000 delivered and none reported dropped; fixed, it passes,
and passes clean under TSan.  `test/cbmc/tntring_harness.c` proves the
ring and its park handshake (no lost wake, FIFO, nothing lost or
doubled) and fails on each of three planted bugs.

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

## FIXED (2.2): xtc_log printed records a writer had not finished

**What it was.**  A writer claimed a slot with a fetch-add of the ring's
tail and then filled it; `xtc_log_drain` printed every slot below the
tail.  A slot claimed but not yet filled went to the sink as whatever it
held before (an empty body, level TRACE, timestamp 0, or an older
record's text), and the drain then moved past it, so the real record was
never printed.  On overflow the writer moved the head with a CAS it did
not retry, so the drain could re-read overwritten slots.  With one
writer and one drain thread on a 65,536-record ring (nothing wraps),
11,269 of 200,000 printed lines were torn.

**Fix.**  Each slot carries a sequence word (D. Vyukov's bounded queue):
a writer claims a position only when its slot is free for that lap,
publishes it when filled, and the drain stops at the first slot not yet
published.  A full ring still drops the oldest record; if that record is
mid-write or mid-read, the writer drops its own instead of waiting.
Both are counted, so printed plus `xtc_log_drop_count` equals written.
Records are formatted before a slot is claimed, so no caller code runs
while one is held.  `test/m12/test_observability` `/log/mpsc` (4 writers,
1 drain, rings of 4, 64 and 65,536) failed with 25,441 torn records
before and passes after; `test/cbmc/logring_harness.c` proves the ring
over every interleaving of two writers and the drain on a ring that
overflows, and fails on the 2.1 drain and on a drop that skips the
written check.

## CHANGED (2.2): `xtc_runtime_tuning_check_ex` hands the findings to the caller

`xtc_tuning_check` (2.2: `xtc_runtime_tuning_check`) reports only
through the process-wide default logger, so an application that wanted
the findings had to install its logger as the default around the call
and catch other threads' messages with them.
`xtc_runtime_tuning_check_ex(fn, user)` (symbol version `XTC_2.2`) runs
the same probes and calls `fn` once per finding with an
`xtc_tuning_finding_t` (probe name, current value, recommended value,
advice text) on the calling thread; it touches no global state and
returns the number of findings.  `xtc_runtime_tuning_check` is now that
with a callback that logs, and logs the same lines.  The
`xtc_log_set_default` header said it returns the prior default; it
returns `XTC_OK`, and the header now says so.  The new
`xtc_log_swap_default(log, &prev)` returns the replaced logger in one
atomic exchange.

## FIXED (2.2): xtc_metrics_dump_prometheus wrote a page Prometheus rejects

**What it was.**  A histogram was written as `# TYPE x histogram` with
`x_count`, `x_p50`, `x_p99`, `x_p999` and `x_max` samples, which are not
histogram series; a dist as a `summary` of `_mean`, `_variance` and
`_stddev`; names went out verbatim, so `rexis.requests` was an illegal
name; there was no `# HELP`; and each family went through a 1 KiB buffer
that truncated silently.  `promtool check metrics` stops at line 1
("invalid metric name in comment").  `xtc_hist` also had no sum, no bucket
access and no fixed bounds, so an application could not build a standard
Prometheus histogram on it.

**Fix.**  The exposition is the text format 0.0.4: names have every
character outside `[a-zA-Z0-9_:]` made `_`, a histogram is cumulative
`_bucket{le="..."}` through `le="+Inf"` plus `_sum` and `_count`, a dist is
a summary with `_sum` and `_count` and a separate `_stddev` gauge, and the
page is built in one growable buffer.  New (symbol version `XTC_2.2`):
`xtc_metrics_write_prometheus` (the page to a callback, no lock held),
`xtc_metrics_set_help`, `xtc_hist_sum`, `xtc_hist_iterate`,
`xtc_hist_quantiles` (several quantiles from one merge: p50 + p99 + max +
count went from 97 us to 41 us with 48 shards), `xtc_hist_set_scale`
(expose ns as seconds), and fixed-bound histograms
(`xtc_hist_create_bounds`, `xtc_hist_record_value`) whose `le` labels are
exactly the caller's bounds.  promtool 3.12 accepts the new page, lint
included.

**Caveats.**  Anything parsing the old `_p50` lines must read quantiles
with `xtc_hist_quantiles` instead.  The sum makes `xtc_hist_record` one
atomic add dearer: 8.2 to 13.1 ns uncontended on one x86-64 core.  A
log-linear sum wraps at 2^64 (read by Prometheus as a counter reset).

## CHANGED (2.2): procs have names and labels; application tail events; thread identities

Through 2.1 `xtc_proc_opts_t.name` and `xtc_child_spec_t.name` were
accepted and dropped, so every introspection surface showed anonymous
pids, and a plain thread's `xtc_send` carried `XTC_PID_NONE`, so a trace
broke at the hop from a device worker.  Now (symbol version `XTC_2.2`):

- the name is copied at spawn and shown in `xtc_proc_info_t.name`
  (appended), the `xtc_dump` proc lines and the tail SPAWN record (the
  dial9 `spawn_loc`);
- `xtc_proc_set_label` labels the calling proc (`xtc_proc_info_t.label`,
  `xtc_dump`, an `XTC_TAIL_LABEL` event);
- `xtc_proc_info_t.crit_depth` reports the `xtc_proc_critical_enter`
  depth;
- `xtc_tail_app(kind, detail)` and `xtc_tail_app_name(kind, name)` record
  the application's own events under the new `XTC_TAIL_APP` source (a
  dial9 `XtcAppEvent`);
- `xtc_thread_register(name, &pid)` gives a plain thread a pseudo-pid
  (`loop_id` = `XTC_LOOP_FOREIGN`) that its sends carry as the sender
  and its `xtc_tail_app` events as their pid.  It reaches no proc.

`xtc_proc_info_t` grows from 96 to 208 bytes (an append of these
fields after 2.2's `stack_size`; a consumer built against 2.1 keeps
reading its prefix).  The string fields are not
in `xtc_tail_rec_t`, whose layout is frozen: the XTCL dump does not carry
them, the dial9 dump does.  To keep `XTC_LOOP_FOREIGN` out of the loop
id space, `xtc_loop_create` now stops one id earlier, after 4,294,967,293
inits.

## FIXED (2.2): the simulator's net latency dropped sends it had accepted

**What it was.**  Under `xtc_sim_net_latency` a cross-loop `xtc_send`
returned `XTC_OK` at once and the mailbox decided at delivery, when the
seeded latency ran out.  A capped mailbox that filled in the meantime
dropped the message, and so did the simulator's spurious-full buggify,
whose coin was drawn at delivery; either way the sender had been told
`XTC_OK` for a message that never arrived.  Ten sends to a sleeping
cap-2 receiver all returned `XTC_OK` and two arrived; with no cap, net
latency plus buggify lost an `XTC_OK` send in 42 of 64 seeds.  A DST run
that combined net latency with mailbox caps or buggify could report a
lost message, or `XTC_E_DEADLK` from a receiver waiting for it, that no
real build produces.  A message still
in flight when a loop was finalized also leaked.  Only simulator runs
were affected: net latency does not exist outside them.

**Fix.**  The mailbox admits a deferred send when it is sent, under its
lock, as it admits an inline one: a full mailbox refuses it with
`XTC_E_AGAIN`, and an admitted one holds its room until it lands.  At
delivery only the receiver's death can drop it.  A message dropped in
flight (a dead receiver, a finalized loop) is freed.  `test_sim_send_wait`
now runs under net latency and adds a cap-2 burst, a receiver that exits
inside the latency window and a run cut off by its step budget: on 2.2
before the fix 16 of 16 seeds fail (194 sent with `XTC_OK`, 50
received, `XTC_E_DEADLK`); fixed, all pass, and the allocation auditor
counts no message left behind.  Planted bug 49 (`SIM_DROP_LATE`)
restores the old admission and is caught at seed 1.

## FIXED (2.2): a delivery fn that waited for mailbox room broke its simulation run

**What it was.**  An `xtc_sim_external_complete` delivery function runs
on the simulator's own thread, outside any proc, and nothing else runs
while it does.  One that called `xtc_send_wait` or `xtc_reg_send_wait`
on a full mailbox could not be woken: with a timeout the wait took its
deadline from the wall clock and the determinism guard aborted the run
("real clock (CLOCK_REALTIME)"), and with -1 it blocked the only thread
of the run for good.  Every timed plain-thread wait in the library
(`xtc_notify_wait`, the semaphore, gate, locks and rwlocks,
`xtc_future_wait`, the lock manager) read the wall clock for its
deadline, so any of them made from a delivery function tripped the
guard the same way.

**Fix.**  A timed wait made on the simulator's thread off a fiber during
a run never sleeps and reads no clock: virtual time cannot pass while
the only thread is blocked, so it expires at once.  `xtc_send_wait`,
`xtc_reg_whereis_wait`, `xtc_reg_send_wait` and an off-proc
`xtc_svr_call` return `XTC_E_STATE` at once where they would wait
there.  A delivery function uses `xtc_send`; on `XTC_E_AGAIN` the
message is still its own, to keep and retry (hand it to a proc that can
wait).  `test_sim_external` adds a delivery function that meets a full
mailbox, with a timeout and with -1: before the fix the timed run
aborts in the guard and the -1 run blocks (its watchdog reports it); now the
first delivery lands and the other three return `XTC_E_STATE`, with no
guard count.  Planted bug 68 (`SIM_OFFLOOP_WAIT`) restores the old
waits and is caught.  Only simulator runs were affected.

## FIXED (2.2): DST runs that partitioned loops could lose DOWN and EXIT signals

**What it was.**  The simulator's partition (`xtc_sim_partition_set`,
`xtc_sim_partition_isolate`) cut every message between the loops it
separated, system messages included.  A monitor's DOWN or a link's EXIT
from a proc on the far side of the cut was dropped, and nothing sends
one again, so the watcher never learned of the death, even after the
partition healed.  No real build can do this: inside a process a DOWN
or an EXIT is never dropped (it bypasses the mailbox cap for that
reason), and a real network that loses a link reports it.  A DST run
with a supervisor on another loop than its child could then report a
child that was never restarted, a liveness failure, or `XTC_E_DEADLK`
from a watcher waiting for the DOWN, none of them a bug in the code
under test.  A watcher on loop 1 that monitored a proc on loop 0 and
isolated loop 0 got no DOWN; without the partition it got one.  Only
simulator runs were affected.

**Fix.**  A system message (a DOWN, a link EXIT, the library's room and
start notices) crosses a partition; a user message is still dropped and
its sender still gets `XTC_E_AGAIN`.  Under net latency a system message
is deferred like any other and is dropped in flight only if its receiver
dies.  `test_sim_partition` adds a monitor and a trapped link across an
isolated loop: the victim's send to the watcher is refused and its DOWN
and EXIT both arrive, inline and under net latency.  Before the fix it
fails ("down 0 exit 0, want 1 1").  Planted bug 67 (`PART_SYSDROP`)
restores the old cut and is caught at the test's seed.  The partition
does not report a lost link as `XTC_DOWN_KIND_NOCONNECTION`, as a
distributed runtime would; the simulator models one process.

## FIXED (2.2): pdict entries were never released at proc exit

**What it was.**  `xtc_pdict.h` and xtc_pdict(3) say a proc's entries
are freed when it exits and that a destructor registered with
`xtc_pdict_put_with_dtor` runs then.  Nothing called into the
dictionary on the exit path, so every entry a proc did not clear itself
stayed in the side table for the life of the process and its destructor
never ran: three procs that put an entry with a destructor and returned
ran it 0 times.

**Fix.**  The proc exit path releases the proc's entries after its
`xtc_proc_at_exit` hooks (so a hook can still read them), running each
destructor once, however the proc ends (return, `xtc_exit_self`, a
kill, a contained fault).  `xtc_loop_destroy` does the same for a proc it
tears down while parked; those destructors run on the finalizing
thread.  An exit costs one relaxed load when no proc holds entries.
`test/m12/test_observability` `/pdict/exit_cleanup` failed before (0 of
6 destructors) and passes after.  xtc_pdict(3) also gave the wrong
`xtc_pdict_get` signature and a 3-argument `xtc_pdict_put` in its
example; both are corrected, and it now says a destructor must not call
`xtc_pdict_*` (it runs under the dictionary's lock).

## FIXED (2.2): a demand stream granted demand on every empty pull

**What it was.**  `xtc_stream_from_demand` granted one unit of demand on
every `xtc_stream_next`, including a pull that found the channel empty.
`xtc_stream_for_each` retries an empty pull once per yield, so while the
producer was idle the outstanding demand grew by one per consumer
wakeup, and the producer was then held back only by the channel's
capacity, not by the consumer: after 10 empty pulls the channel showed
10 outstanding and the producer could send 10 items to a consumer
waiting for one.

**Fix.**  A pull grants one unit only when the channel has none
outstanding, so the producer runs at most one item ahead of the
consumer however often an empty stream is pulled.  Demand the
application grants itself with `xtc_chan_demand_ask` still adds to
that unit.  `test/m10/test_stream` `/from_demand` (10 empty pulls, then
`outstanding == 1`) failed before (10) and passes after.

## FIXED (2.2): an RCU read-side on a fiber took a global lock

**What it was.**  `xtc_rcu_read_lock` and `xtc_rcu_read_unlock` on a
fiber (any fiber, in every build) looked the fiber's reader slot up in a
table under the RCU subsystem's one mutex, twice per bracket.  So
`xtc_cskip` and `xtc_chash` readers on fibers serialized on that lock,
contrary to xtc_rcu.h ("wait-free readers ... no atomic
compare-exchange on the fast path") and xtc_cskip(3).  On a 48-core
x86-64 host an empty bracket cost 7-8 ns on OS threads and, with one
fiber per loop, 47 ns with one reader, 390-510 ns with four and
1,930-2,060 ns with eight.  Eight fibers doing `xtc_cskip_floor` on a
1,024-key map took 3,340-3,810 ns per lookup against 85-95 ns on
threads.

**Fix.**  A fiber caches its reader slot in its task the first time it
enters a read-side, so later brackets take no lock: an empty bracket
costs 9.4-10.4 ns on a fiber for one to eight readers (7-9 ns on
threads, unchanged), and the eight-fiber `xtc_cskip_floor` costs
87-89 ns.  The slot stays per fiber, not per thread, because a fiber may
yield, park or migrate to another loop inside a read-side; the
simulator takes the same path.  `xtc_rcu_fini` bumps a generation that
retires every cached slot, so a fiber that lives through a fini and an
init registers again (`test_sim_rcu`'s reinit phase; planted bug 54
makes the fiber keep the freed slot, and DST catches it as a reader
seeing a freed node).  `test/m13/test_rcu` `/fiber_readers_migrate`
runs eight migratable reader fibers holding read-sides across yields
on four loops against a synchronizing writer.

The same generation now covers OS threads.  `xtc_rcu_fini` freed every
thread's reader slot but cleared only its caller's pointer to it, so
another thread that had read before the fini kept writing the freed slot
after an `xtc_rcu_init`, synchronize did not scan it, and an object that
thread held was freed under it (`test/m13/test_rcu`
`/thread_reader_after_fini` failed before, passes after).

## CHANGED (2.2, 2.1.3): the `__os_*.3` man pages are no longer installed

`make install` and `meson install` installed the ten man pages of the
internal OS layer (`__os_alloc.3`, `__os_atomic.3`, `__os_cpu.3`,
`__os_crypto.3`, `__os_errno.3`, `__os_mutex.3`, `__os_thread.3`,
`__os_time.3`, `__os_tls.3`, `__os_tuning.3`), which document functions
a consumer may not call (API rule 3).  They stay in the source tree for
the library's own developers, and the four public pages that cited them
(`xtc_alloc_audit`, `xtc_atomic`, `xtc_io`, `xtc_loop`) now point at
public pages.  `test/dist/test_install_headers.sh` fails if any `__*`
page is installed: before, all ten were.

## FIXED (2.2, 2.1.3): an installed consumer saw version 0.0.0 and no TLS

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
"0.0.0-unconfigured tls=0 io=0 same=0", after "2.2.0 tls=1 io=1
same=1".  A `meson install` ships it too.

## FIXED (2.2, 2.1.3): 83 installed declarations lacked `XTC_API`

**What it was.**  `XTC_API` marks a declaration for export from a
Windows DLL (xtc_export.h); 83 functions in the installed headers had
none: 26 in xtc.h (`xtc_strerror`, `xtc_malloc`, `xtc_free`,
`xtc_clock_mono`, ...), 22 in xtc_fs.h, 15 each in xtc_proc.h (with the
recovery-frame hook `__xtc_proc_recovery_slot`) and xtc_tnt.h, 2 in
xtc_net.h, and one each in xtc_exec.h, xtc_slab.h and xtc_dio_sched.h.
The three Windows recovery hooks (`__xtc_recovery_prep`, `_ctx`,
`_result`) had none either.  A DLL build would not have exported them,
and a consumer would have failed to link.  xtc.h, xtc_fs.h and
xtc_tnt.h did not include xtc_export.h at all.  Nothing changed on ELF
or Mach-O, where `XTC_API` is empty: every one of these was already
exported from libxtc.so through the version script.

**Fix.**  Every declaration carries `XTC_API`, and the three headers
include xtc_export.h.  `test/dist/test_header_api.sh` (in `make check`)
prints every declaration the installed headers make, on the host's,
the `_WIN32`, the `__APPLE__` and the `__FreeBSD__` branches, and fails
on one without `XTC_API`: 83 names before, none after (796
declarations).  The Windows build is still a static `xtc.lib`; see
docs/windows-matrix.md.

## FIXED (2.2, 2.1.3): `XTC_AIO_FORCE_OFFLOAD` could change a simulation run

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

## FIXED (2.2, 2.1.3): a fire-and-forget coroutine was kept until its loop was destroyed

**What it was.**  A coroutine spawned with `xtc_async(loop, fn, arg,
NULL)` has no handle, so nobody can await it, but its task and its
coroutine state stayed on the loop until `xtc_loop_fini`, as a handed-out
handle's must.  400,000 such coroutines on one loop held 129 MB of RSS
at the end of the run; 400,000 procs, which are reclaimed when they
finish, held 4.4 MB.

**Fix.**  A coroutine spawned without a handle is reclaimed when it
returns, by the same path a proc's fiber takes.  A handle that was
handed out keeps its lifetime, so `xtc_coro_join` (2.2's name for
`xtc_await`) can still read its result until `xtc_loop_destroy`.  The
400,000-coroutine run now holds 4.2 MB (on a
48-core x86-64 host, io_uring build, three runs each: 129,220-129,228
KiB before, 4,248 KiB after).  `test/m4/test_async`
`/C12_async_detached_reclaimed` (20,000 fire-and-forget coroutines,
allocations counted through the allocator hook) left 40,001
allocations before and passes after.

## FIXED (2.2, 2.1.3): out of memory, `xtc_lrlock_apply_op` lost the write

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

## FIXED (2.2, 2.1.3): out of memory, `xtc_rcu` freed objects under their readers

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

## CHANGED (2.2): `xtc_aio_*` return system errors in their own band, `XTC_E_SYS(errno)`

**What it was.**  `xtc_aio_pread`, `_pwrite`, `_preadv`, `_pwritev`,
`_fsync` and `_fdatasync` (and `xtc_iosched_write` / `_flush`, which
pass their failures on) returned a failed operation as a raw negative
`errno` through the same `int` the `XTC_E_*` codes use, and the two
spaces overlap: -1 to -14 are both errnos and `XTC_E_*` codes.  `-EIO`
equals `XTC_E_AGAIN`, `-EBADF` equals `XTC_E_VERSION`, `-EAGAIN` equals
`XTC_E_NOTFOUND`, `-ENOMEM` equals `XTC_E_IO`, so `xtc_strerror` named
the wrong error: a read of a bad fd printed "version mismatch".

**Change.**  New in `xtc.h` (symbol version `XTC_2.2`):
`XTC_E_SYS_BASE` (-4096), `XTC_E_SYS(e)` (= `XTC_E_SYS_BASE - e`),
`int xtc_err_errno(int rc)` (the `errno` inside the band, else 0), and
`int xtc_err_from_errno(int neg_or_pos_errno)`.  `xtc_strerror` reads a
code in the band as "system error: " plus the C library's text
(`strerror_r`, `strerror_s` on Windows, in a per-thread buffer).  The
six `xtc_aio_*` calls and the two `xtc_iosched_*` calls now return
`XTC_E_SYS(errno)` for every system error, including a refused
blocking-pool offload (`XTC_E_SYS(EAGAIN)` / `XTC_E_SYS(ENOMEM)`) and
an out-of-range `iovcnt` (`XTC_E_SYS(EINVAL)`).  No errno return was
kept as it was, because every one of them collides or can collide with
an `XTC_E_*` code.  The `res` field of an `xtc_aio_t` submitted with
`xtc_io_aio_submit` still holds the raw negative `errno`, and the
experimental tnt I/O completion's `body.io.result` is unchanged.  The
simulator's file AIO now reports the `errno` it simulates (`EIO` for a
faulted fsync, `ENOSPC` for a full disk) instead of -1.  A code from
-15 down to -4095 still reads as "unknown".

**Migrating.**  A caller that tested `rc < 0` or compared the byte count
needs no change.  A caller that compared against a negative errno uses
the band: `rc == -EIO` becomes `xtc_err_errno(rc) == EIO`, which is the
one-call migration.  `test/m4/test_aio` `/badfd` and `/badfd_offload`
(pread, pwrite and fdatasync of fd -1) failed before with `-9 == -4105`
and pass after.

## Linux/XFS: io_uring WAL writes go to io-wq once per timestamp tick

On XFS an in-place `O_DIRECT` write that must update the file's mtime
and ctime cannot do it without blocking, so io_uring's non-blocking
first attempt fails with `EAGAIN` and the write is redone on an io-wq
worker thread (a punt).  On Linux 6.12 the update is needed once per
timestamp tick (the kernel's coarse clock: 4 ms at HZ=250, 1 ms at
HZ=1000), so a file written continuously punts its first write of every
tick.  From Linux 6.13 XFS keeps multigrain timestamps: after anything
reads the file's ctime (a `stat`), the next write takes a fine-grained
time and so needs an update even within the tick, so once per tick
holds only while nothing stats the file.  sqlxtc's log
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
non-blocking timestamp updates", commit 85c871a02b03, which at first
made XFS refuse every such update), and XFS then records a `lazytime`
update in memory without blocking ("xfs: enable non-blocking timestamp
updates", commit 08489c4f4133, also in 7.0): plain liburing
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

**Still open.**  The 1.60 notes blamed a 25-35 ms spike in some 30 s runs on a thread that
naps inside the commit path and is woken late by the host (about 27 ms timer wake-ups on 2 of 64
vCPUs of one virtualized host).  That premise was not reproduced on a 32-vCPU x86-64 Linux host
whose disk takes about 2.3 ms per fdatasync: 127.5 million 20 us clock_nanosleep wake-ups over
300 s on all 32 vCPUs, none later than 2 ms, and no engine nap longer than 2 ms during the
benchmark.  On that host the open-loop transfer benchmark at half load with 32 clients had one
spike in every run, and it was the WAL segment roll: 17.6 ms on the commit path (create the
segment, write and fdatasync its header, two directory fsyncs, the unlinks), during which every
committer waited.  Since 2.7 the next segment is made in the background and a roll writes only
its header (2.6 ms), and the unlinks of the released segments run after it.  That reduced the
spike without removing it.  A trace shows the commits' waits in the spike spanning exactly the
background step that runs after the roll: the unlink of the old 64 MiB segment, its directory
fsync, and the next segment's fdatasync and directory fsync, about 17 ms.  Those calls run on
another thread, so the link is the file system (on ext4, most likely its journal, which the trace
did not show), not a wait in the engine.  Three interleaved 30 s runs on ext4: p99.9 35.8-38.9 ms
-> 20.5-22.8 ms, max 48.3-50.6 ms -> 32.6-34.1 ms, the offered 6,171 transactions/s achieved in
both.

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
  skips, on an aarch64 Linux build without the redirect.  (2.4: x86-64
  musl too; see the CHANGED (2.4) section at the top.)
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

## BY DESIGN: what the sqlxtc store costs on disk, and the log's format

Deliberate trade-offs, each with the measurement behind it.  Nothing
here is an unfixed defect: a reader deciding whether the sqlxtc example
suits a workload wants these numbers, and several entries name the
alternative that was measured and declined.

* **The store is larger than SQLite's on disk.**  Measured on stores
  each engine built from the same load (allocated blocks, XFS):

  | store | SQLite | sqlxtc page file | sqlxtc page file + log |
  | --- | --- | --- | --- |
  | ledger, 100k accounts, 2M transfers | 267 MB | 455 MB (1.70x) | 728 MB (2.73x) |
  | TPROC-C, 10 warehouses | 899 MB | 1,216 MB (1.35x) | 2,303 MB (2.56x) |
  | TPROC-C, 50 warehouses | 4,498 MB | 6,040 MB (1.34x) | 11,413 MB (2.54x) |

  Every row of that table is stale by a release or more, and the storage
  rewrite below changes the log column outright, so read it as the shape
  rather than today's number: the ledger and 10-warehouse rows are 2.0's
  (1.60: 460 MB and 1,222 MB; 1.58: 2.56x and 3.61x for the page file;
  1.59: 488 MB, 1.83x, for the ledger), and the 50-warehouse row is
  1.59's.  Where the rest goes:
  * **The log.**  SQLite in WAL mode checkpoints its log back into the
    database and truncates it.  sqlxtc 2.4 flushes its row log's
    nursery into run files once the log written since the last flush
    passes `--checkpoint-mb` (default 64 MiB) and deletes the log
    segments below the flush boundary, so the log segments stay about
    `--checkpoint-mb` plus a segment.  The run files sit in the same
    `NAME-wal` directory and hold every row version flushed since the
    store was made: nothing merges them until phase (d) of the storage
    redesign, so the directory grows with the write volume, not with
    the live data (89 runs and 1.45 GiB after a 10-minute mixed
    write load; 41 runs and 203 MiB for 140 MB of live rows).
    (Through 2.3 sqlxtc kept a compacted log of the live rows, about
    the size of the live data.)
    The measurements in the table are 2.0's.
  * **Per-entry overhead.**  Every table row carries a 20-byte version
    key (table id, rowid, inverted commit timestamp; about 9 bytes
    stored after prefix compression) and every entry a 10-byte slot,
    against about 4-6 bytes of cell overhead in SQLite.  An 8-byte slot
    was measured for 2.0 (23 MB less on the ledger) and not adopted: its
    shorter key head made the range reads 2.3-2.8% slower.
  * **Index fill.**  Index leaves split at about 70% full (SQLite's
    redistribute-before-split keeps about 90%).  Redistribution is a
    build option (`-DBT_SHIFT_PCT=80`: 81-83% fill, the ledger page
    file 9.6% smaller), off by default because it cost the 16- and
    64-connection write shapes 7-10%.  The default trades disk for write
    throughput; a build that wants the other side asks for it by name.
  * **Old versions.**  Versions no snapshot can see are reclaimed by
    autovacuum while the server runs, and the rest at a clean close,
    which leaves none in the page file (2.4: every current version is in
    the row log, and the page file holds only superseded ones).  Through
    2.3 a load left about 5 per updated row (the ledger's accounts
    table: 512k versions for 100k rows, 31 MB).  A crash open starts a
    fresh page file, so none survive a crash either.  The pages freed
    are holes on the saved freelist: allocated size drops, the file's apparent
    size does not until they are reused.
  * **Growth steps.**  An open store's page file is grown ahead of its
    pages, an eighth of its size at a time (1 to 8 MiB), so a page
    write-back never extends the file (an io_uring write that extends
    a file runs on an io-wq worker).  A clean close trims the unused
    tail; a store that crashes keeps it (at most one step) until its
    next clean close.
* **The WAL frame checksum is CRC32C, which 1.58 cannot read.**  1.59
  reads logs written by
  1.58 (FNV-1a frames) and mixed logs, but 1.58 cannot read a 1.59 log.
  That is the downgrade rule working as written, not a compatibility
  break: a downgrade is supported only between LTS releases,
  and only to the immediately previous LTS.  2.1 is the first LTS line
  (`lts/2.1`, 2.1.8 at the time of writing), so within it every 2.1.x
  reads what every other 2.1.x writes, in both directions, except where
  a release's notes name a case.  There is no supported downgrade from a
  development release (a 2.4 tree, or any vYYYY.MM.DD) to 2.1.x, and
  none from any 1.x to an earlier 1.x: 1.x predates the LTS lines
  entirely.  See
  [ABI stability]({{ '/reference/abi-stability/' | relative_url }}),
  "Long-term support and release lines" and "Downgrades".

## BY DESIGN: sqlxtc pool sizing, restart cost, and the hot-row hold

Four deliberate behaviours of the sqlxtc example's storage, each
measured, plus the one cost a later release removes (the index rebuild,
which phase (f) of the storage redesign replaces with index redo).

* **The buffer pool is sized from the store and from memory;
  `--storage-frames` pins
  it.**  The buffer manager's own default is 256 pages (1 MiB), which
  costs a store of any real size several times its throughput: for
  TPROC-C at 10 warehouses (about 7 GB) on a 128-vCPU host, 262144 pages
  (1 GiB) measured best (49.8k tpmC at 8 connections) and smaller pools
  spent most of their CPU in the CLOCK sweep (65536 pages: `evict_one`
  78% of the server at 8 connections, 8.4k tpmC).  Since 2.4 a server
  given no `--storage-frames` sizes the pool itself: a quarter of the
  bytes of the page file and the run files, but no more than a quarter
  of `xtc_mem_max()` (the cgroup v2 `memory.max` of its own cgroup, else
  the host's memory) nor 1 GiB of frames, floored at 256 pages, with the
  bound that decided logged at the start.  The memory bound is not
  cosmetic: sized from the store alone, a 275 MiB store chose a 68 MiB
  pool on any host, and under `MemoryMax=64M` the start SUCCEEDED and
  the first table scan was OOM-killed, because the pool is allocated but
  untouched until a read needs a frame (the same store runs with a 16
  MiB pool there now).  An explicit
  `--storage-frames` is used as given and is NOT bounded by memory, with
  a warning naming the value to pass when it is below
  the store's pages and runs.  The size does not change while the store
  runs; a restart re-sizes.  Since 1.59 the trickler visits at most
  16384 frames a pass, so a large pool no longer costs a full-pool walk
  every 5 ms; in process, TPROC-C at 10 warehouses runs best with a pool
  that holds the store (1048576 pages, 4 GiB), which an operator asks
  for by name.
* **A checkpoint costs CPU and write bandwidth while it runs.**  When
  the log written since the last flush passes `--checkpoint-mb`
  (default 64 MiB), or the nursery passes 65536 rows, the nursery is
  written into a run file (2.4; through 2.3 every live row was dumped
  into a new log).  Commits keep running during the flush.
* **Restart after an unclean stop rebuilds the indexes.**  The row
  log's recovery replays one nursery of log (2.4); after a clean
  shutdown, which flushes a nursery past a sixteenth of its bound,
  almost nothing.  After a crash the
  page file starts empty (it holds only the indexes and the superseded
  versions old snapshots read, and no snapshot survives a crash), and
  every index is rebuilt from the row log, which takes time proportional
  to the table and its indexes.  Measured at 1,000,000 rows of about 230
  bytes with a 4096-frame pool: 200-205 ms with no secondary index and
  1,511-1,582 ms with two (one single-column, one composite), so about
  0.2 s per million rows plus about 0.65 s per million per secondary
  index.  A crash open of a 200k-row table with
  no secondary index took 25-27 ms with a cold page cache (2.4 phase b;
  478-482 ms before the row log).  Through 2.3 it
  replayed the whole log: a 10-warehouse TPROC-C store killed after
  150 s of load at 8 connections took 47 s to reopen (1.58: 71 s).  After
  a clean SIGTERM drain it reopens in a fraction of a second, because
  the page file and its indexes are trusted.  The rebuild is the one
  item here that a later release removes rather than accepts: phase (f)
  of the storage redesign gives the indexes their own redo.  Since 1.59
  the engine keeps no double-write ring either (it protected nothing in
  this mode and cost about 1,000 fdatasyncs a second under TPROC-C).
* **TPROC-C scaling is bounded by hot rows.**  A Payment holds its
  warehouse row from its first UPDATE to COMMIT (about 9 ms at 32
  connections), so throughput per warehouse levels off; connections
  beyond a few per warehouse wait on row intents.  That is TPC-C's own
  contention on a small warehouse count, not a limit of the engine: the
  workload names the hot row, and no storage layer can let two
  transactions hold one row's write intent at once.
* **Conflicts are reported, not hidden.**  SNAPSHOT and stronger fail a
  conflicting write at the statement with "could not serialize"; the
  transaction is then aborted (later statements fail until ROLLBACK).
  READ COMMITTED, autocommit, and a transaction's first statement re-run
  on a fresh snapshot (at most 8 times), waiting for the row's holder
  first.  Reporting the conflict is the correct behaviour for snapshot
  isolation, and the retry rules above are the contract, not a defect to
  work around.
* **Rows over about 1,000 bytes go out of line.**  Since 1.59 an inline
  entry on 4 KiB pages holds up to 1,010 bytes (1.58: 506), so TPROC-C's
  662-byte customer row stays inline; a larger value goes out of line on
  its own pages.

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

**The FENCE exec kind reached the simulator in 2.2.**  Through 2.1 the
simulation backend had no hook to make a registered fd ready at a
virtual time, so a FENCE group, which parks on a device fd, was not
sim-reachable.  2.2 added that hook, `xtc_sim_fd_ready_at` (below), and
the FENCE kind and `xtc_accel_wait_fence` have run under DST with a
simulated device's fd since (`test/sim/test_sim_fd_ready.c`).  2.4
extends the kind to FreeBSD and illumos as well (see the
`xtc_accel_wait_fence` entry at the top of this document).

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
(in 1.50 a zeroed opts there still verified nothing), but until 2.7.0
and 2.1.11 such a client failed every handshake (see the FIXED (2.7.0,
2.1.11) entry).  Since 2.7 SChannel implements `xtc_tls_set_hostname`.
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
## BY DESIGN: the limits of the example programs

The example programs are teaching code built on libxtc's public API.
After the 1.55.0 production-readiness review their durability and
isolation defects were fixed (1.56); what follows is the scope each one
was written to, not a list of unfinished work.  Where an entry names
later work (the index redo, the per-sector torn-write marker) it says
which storage phase does it.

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
  index insert is refused.  The 4096-byte bound is the example's choice:
  every record path in vexec.c uses a stack buffer of that size, and
  raising it means heap-allocating them all in code written to be read.
  `test_btree_limits` pins both bounds.
* **sqlxtc crash recovery rebuilds every index.**  It does not yet
  trust the on-disk pages, their double-write buffer, or page LSNs
  (`xstore_recover_inplace` is exercised by tests only).  The row log's
  own recovery replays the log from the last flush boundary (one
  nursery), and the rows are no longer in the page file (2.4), but the
  index rebuild is proportional to the table until phase (f) of the
  storage redesign gives the indexes their own redo.
* **sqlxtc fail-stops on a log I/O error.**  Any write-ahead-log write or
  fsync error (ENOSPC, EIO, EFBIG) fails the transactions in that batch
  and every later write with an I/O error until the server restarts;
  acknowledged commits are durable.  A nursery flush that keeps failing
  does the same once the nursery is at twice its bound (2.4).  The
  superblock (clean flag) is a single pwrite at offset 0, not
  double-written: it is one 4 KiB sector holding a clean flag, and a torn
  one reads as unclean, which is the safe answer and the reason it needs
  no second copy.  Damage in an older log segment, a missing segment, or
  a log that ends short of where a clean close left it refuses the
  start, naming it (2.4); only the newest segment's torn tail is cut.
  The torn-tail test is "some 512-byte file-aligned sector of the
  failing frame's extent is all zero" (a sector the write never
  reached); since 2.7 every frame carries a non-zero stamp at every
  512th byte and ends in a non-zero byte, so that holds for every row
  (see FIXED (2.7.0) above).  The frames of a segment written before
  2.7 are read with the old limit, and the open logs at WARN the frames
  and bytes a cut discarded.
* **sqlxtc serialization failures are reported to the client.**
  SNAPSHOT, REPEATABLE READ and
  SERIALIZABLE fail a write-write conflict at the conflicting statement
  (1.58: row write intents; before 1.58, at COMMIT) with "could not
  serialize access due to concurrent update".  Clients must retry, which
  is snapshot isolation's contract rather than a gap in the engine.
  Autocommit statements re-run on a stale conflict instead (2.3.0: a
  multi-row INSERT too, which then reports a lost key race as UNIQUE);
  a deadlock still fails one of them.
* **kaka is not Kafka.**  It spawns one proc per connection, has no
  consumer-group membership/rebalancing, no time-based retention, and no
  METADATA request.  Produces are acknowledged only after a group-commit
  fdatasync (`--fsync-interval-ms` relaxes this).  Those absences are
  the example's scope line: it demonstrates a durable log over libxtc's
  API, and a broker's cluster protocol would bury that.
* **rexis `--cores` pins; it does not add threads.**  The server runs one
  event loop unless `--loops=N` is given; with N > 1 the connections
  spread over N loops but every command still takes one keyspace latch,
  so writes do not run in parallel.  Sharding the keyspace would be a
  redesign of an example, not a library gap.  `--max-memory` bounds the
  keyspace
  and every client's query/output buffers; a client over its output
  limit is disconnected.  A value of 4 KiB or more that a GET reply is
  still sending stays allocated (and charged to the client's budget)
  after a SET or DEL replaces it, until the reply has left.
* **sqlxtc restart after kill -9.**  For about 50 ms after the killed
  process is reaped, the kernel can still accept a connection on its
  listening socket and then reset it.  Nothing is acknowledged on such a
  connection; a client retries.  A graceful SIGTERM closes the listener
  first and is unaffected.  The window is the kernel's: a listening
  socket's backlog lives until its last descriptor closes, and nothing
  in the example can close one faster than SIGKILL already did.

## BY DESIGN: deferred kills, handle lifetimes, and poll/select scaling

Four library contracts a caller has to know, each deliberate.

* **A kill into a kernel-owned or pool-owned operation is deferred.**
  `xtc_exit_pid` reaching a proc in an `xtc_aio_*` operation or an
  `xtc_blocking_run` offload is delivered when that operation returns
  (the kernel, or the pool worker, owns the frame until then) and
  reports `XTC_KILL_DEFERRED`; see
  "CHANGED (2.0): late kills" for the measured delays.  `xtc_await` and
  every other park deliver at once.  2.4 extends the same contract to
  the new path operations (`xtc_aio_open`, `_stat`, `_rename`, `_unlink`
  and `_dir_read`).  Real cancellation would mean an
  `IORING_OP_ASYNC_CANCEL` plus a per-operation cancel path and a
  cancellation story for a pool thread that is already inside a blocking
  call; delivering on return, and saying so in the return value, was
  chosen over that.
* **An `xtc_timer_set` handle is the caller's to release.**  With a
  non-NULL `out_timer`, a handle that is never
  passed to `xtc_timer_detach` stays allocated (~128 B) until
  `xtc_loop_destroy`.  Pass NULL when no handle is needed.  The leak is
  bounded but used to be silent; since 2.4 the loop counts the handles
  it has handed out and not taken back, `xtc_loop_destroy` logs a
  non-zero count at `XTC_LOG_DEBUG`, and `xtc_inspect_loops` publishes
  the live count as `xtc_loop_info`'s `timers_held`.  A non-zero count is
  not an error on its own, since a live timer's handle is legitimately
  held until it fires or is cancelled, but one that only grows is a
  caller forgetting to detach.
* **The poll and select backends do O(registered fds) work per wait.**
  That is poll(2) and select(2)'s own interface: the kernel takes the
  whole set on every call, so no implementation can do better.  Measured
  216k round-trips/s with no idle
  connections, 57k at 10k idle and 7.5k at 30k idle.  Use epoll,
  io_uring, kqueue or event ports for many mostly-idle connections;
  these two backends exist for portability, not for scale.
* **There is no built-in TLS idle timeout.**  Bound one with
  `xtc_proc_wait_fd` timeouts; `xtc_tls(3)` DEADLINES shows the pattern.
  How long an idle connection may live is application policy, and the
  mechanism to enforce it is already public.  The handshake is no longer
  in this bullet: 2.4 added `xtc_tls_handshake_deadline`, which runs the
  whole handshake under one absolute `xtc_clock_mono` deadline.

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

* A task created with `xtc_async` (or `xtc_coro_spawn`).  Its handle is
  documented as valid for the loop's lifetime and `xtc_await` reads the
  finished coroutine's result through it.  A plain `xtc_task_spawn` task
  is not retained: its struct is recycled when it returns
  `XTC_TASK_DONE`, and a later spawn may return the same pointer.  Since 2.1 a finished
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

## Platform runtime-verification status (2.4)

Which platforms run the test suite at RUNTIME versus which only compile,
with the date each was last verified.  A platform in per-commit CI
carries no date: every push is its verification.

- Linux (epoll + io_uring), macOS (kqueue): runtime-verified on every
  commit in CI.  macOS also had its first NATIVE run (outside the CI
  runner) on 2026-11-27, on an Apple M1 under macOS 15.8.3: 144 C tests
  and 48 shell tests pass, and `make check-dst` is green there (80 OK,
  0 FAIL) for the first time, since the determinism guard did not
  compile on Darwin until 2.4.
- FreeBSD 15 (clang, kqueue): in per-commit CI via a FreeBSD VM on the
  Linux runner (vmactions/freebsd-vm), full `gmake check` plus the USDT
  probe checks under the real DTrace.  Also verified by hand on a
  FreeBSD 15.1 host, 2026-11-26: build with 0 warnings, `gmake -k check`
  all tests passed, 45 shell tests, `check-dst` 87 OK.
- RISC-V 64 (Linux, gcc): in per-commit CI via QEMU user-mode emulation
  (the riscv64-qemu job: cross-arch build plus the C unit and property
  suites), which catches width, endian and atomics bugs.  Also verified
  on a native RISC-V host, 2026-11-26: build with 0 warnings,
  `make -k check` all tests passed, 45 shell tests.
- illumos (SunOS 5.11, gcc, event ports): verified by hand on an x86-64
  illumos host, 2026-11-26, as part of the 2.1.8 qualification: build
  with 0 warnings, `gmake -k check` all tests passed (140 C tests, 45
  shell tests).  The 2.1.7 and 2.1.8 rounds found and fixed four shell
  test portability defects there, which no other platform had surfaced,
  because the check loop stops at the first failure and the earlier
  releases never reached the later scripts.  A big-endian sparcv9 host
  ran the suite in 2026-07, including the property suites, OpenSSL 3 and
  the native event-port file AIO (`SIGEV_PORT` to `PORT_SOURCE_AIO`);
  that host is the byte-order coverage and is not run every round.
  illumos is NOT in per-commit CI, deliberately: there is no GitHub
  illumos runner, and running OmniOS or OpenIndiana in a nested QEMU VM
  on the Linux runner is slow and flaky enough not to be worth the
  per-commit cost (unlike FreeBSD's mature VM action or RISC-V's fast
  qemu-user).  It stays a periodic manual re-verification; an x86-64
  illumos CI experiment is a possible future item, not an easy one.
- Windows (IOCP): the backend is runtime-verified, most recently on
  2026-11-27 on Windows Server 2025 x64 under MSVC 19.44, where the
  `dist/build_msvc.bat` gate was green with 0 failures.  See "IOCP
  backend status" below for the full verification history and the one
  open AFD driver defect.  Per-commit Windows CI stays an MSVC
  `xtc.lib` plus smoke build; the hard gate runs on a host by hand, by
  decision.  A handful of tests do not run there and cannot: they use
  `socketpair(AF_UNIX)`, `fork()`, `getrusage` or POSIX signals, which
  Win32 has no clean equivalent for.  One of them, `test_pgmock_smoke`,
  is a mechanical Winsock port rather than a design limit, and is
  wanted; it waits on host time, not on a decision.
  `docs/windows-matrix.md` carries the per-test status.
- AIX (pollset): compiles only, never built or run in CI, and not a
  supported target.  See "AIX: not a supported target" below for the
  reasons; it is a decision, not a gap to file.

## RESOLVED: native stack backtrace beyond execinfo

**Status:** real backends added, and every one of them has run on its
platform.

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
  - libunwind on x86-64 MUSL (2.4): `--with-libunwind=yes` against musl
    libunwind 1.8.3 selects `XTC_HAVE_LIBUNWIND`, and `test_backtrace`
    passes both cases with dladdr-symbolized names.
  - libunwind addresses-only path (dladdr disabled): `test_backtrace`
    passes on frame count alone.
  - All three Unix variants compile `-Wall -Wextra -Wpedantic` clean.

**Verified on Windows (2026-08, cloud Windows Server 2022, MSVC 2022):**
the DbgHelp path ran on the host.  `test/m12/test_backtrace_win.c`, a
plain exit-0/1 driver written for this (munit needs `<sys/wait.h>`),
captured 5 frames from a known call nest and `SymFromAddr` resolved a
function name in the symbolized output.  `m12/test_backtrace` itself is
in the `dist/build_msvc.bat` gate, which has been all-pass on every host
run since.

**The honest remaining gap:** a platform with neither execinfo nor
libunwind still gets the no-op stub, and says so
(`__os_backtrace_supported()` returns 0) rather than pretending to walk
a stack.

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

<!-- fragment -->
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

<!-- fragment -->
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

* 2026-11-27, Windows Server 2025 x64, MSVC 19.44: the whole gate green,
  rc 0, 0 failures, with the one POSIX-only driver skipping
  (`tnt/test_tnt`).  Every leg ran: the ml64 fcontext assembly, the
  library, the smoke test, the deprecated-name bridges, C++ coexistence
  for each installed header alone and all of them linked together, the
  munit subset, and the standalone driver.
* 2026-11-27, santorini, MSVC 19.4x native ARM64 and emulated x64, plus
  clang64: `m8/test_proc_wait_fd` ported and added to the gate, 4 cases
  passing and 1 Linux-only case skipping on each toolchain.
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

   Latency caveat, and a deliberate decision (measured, not
   theoretical): GetQueuedCompletionStatusEx's
   millisecond timeout is quantized to the process's current Windows
   timer resolution, which defaults to ~15.6 ms (the classic 64 Hz
   system tick) unless something has raised it.  On the cloud host used
   for this work the observed worst-case echo latency was ~15.6 ms
   regardless of the 8 ms constant; calling timeBeginPeriod(1) (from
   ANY process on the system, not necessarily this one) measured
   ~3-5 ms instead.  libxtc does not call timeBeginPeriod itself, and
   will not: it
   would raise the SYSTEM's timer resolution for as long as this
   process runs, a global side effect this project does not impose on
   an embedder's behalf (the same reasoning as not pinning threads to
   cores).  An application that wants tighter Windows socket-readiness
   latency than the default tick can call timeBeginPeriod(1) itself, and
   then owns the side effect.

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
per-test matrix is in docs/windows-matrix.md):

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
   (`m1/test_thread` T1/T2); see docs/windows-matrix.md.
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
`docs/windows-matrix.md`):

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
    (a `test_msleep` shim).  `test_proc_wait_fd` used `pipe(2)` +
    `clock_gettime(CLOCK_PROCESS_CPUTIME_ID)` + pthreads; ported in 2.4
    to `io_pipe_compat.h`, `GetProcessTimes` and `__os_thread_create`,
    and verified on santorini under MSVC (native ARM64 and emulated
    x64) and clang64 before landing: 4/4 pass, with the Linux-only
    `/no_probe_per_park` fcntl-interposer case skipping.  It is now in
    the `build_msvc.bat` gate.

**Native file AIO (mechanism):** `xtc_io_aio_submit` issues overlapped
`ReadFile`/`WriteFile`; `fsync`/`fdatasync` have no async form on
Windows (FlushFileBuffers is synchronous) and are offloaded.  Round 1
joined the OVERLAPPED.hEvent to the WaitForMultipleObjects set and was
verified on santorini under VS2022 (17) and VS2026 (18) by the smoke
test (an overlapped pwrite+pread round-trip).  Round 2 instead reaps
the AIO completion from the port (no hEvent), which the 2026-08 run
verified with 8 overlapped operations at distinct offsets.

### The Windows test host runs by hand, by decision

The full Windows matrix runs on a Windows host that an operator drives,
not from CI: `dist/santorini-matrix.sh` on santorini, or
`dist/build_msvc.bat` on a cloud Windows host over ssh.  Per-commit
Windows CI is deliberately the smaller thing, an MSVC `xtc.lib` plus the
smoke build on `windows-latest`.

That is a decision rather than an open task, and its cost is the gap
between a push and a Windows result: a Windows regression surfaces at the
next host run, not in the pipeline.  Closing it means a self-hosted
Windows runner (a machine to own, patch and trust with a repository
token) or a cloud Windows runner per push, and the project has not
judged the Windows change rate high enough to pay either.  Note that the
host gate is not a lesser test for being manual: it is the all-pass hard
gate over the munit subset, while CI's Windows job only builds and
smoke-tests.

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

Offloaded to the blocking pool, by decision (native AIO there is a
thread-hop removal, not a correctness gap):

  - **epoll / poll / select** (Linux without io_uring, generic POSIX):
    the only zero-thread clean form is libaio (`io_submit` plus an
    eventfd via `IOCB_FLAG_RESFD`), which adds a dependency; POSIX AIO
    with `SIGEV_SIGNAL` is signal-safety-hazardous, and `SIGEV_THREAD`
    reintroduces the very thread hop it would remove.  On Linux the
    zero-thread answer already exists and is native: io_uring.  So this
    target has near-zero value and stays offloaded.
  - **AIX**: AIX `aio_*` (or the legacy LIO interface) would work, and
    there is no test host to verify it on, which is the same reason AIX
    is not a supported target at all (see below).

The offload fallback makes "write storage code once as if AIO is always
available" hold on all of these today; it is correct and complete, and
native completion would only remove the thread hop.

**Decision (updated 2026-07): illumos native AIO is DONE and verified;
epoll/poll/select and AIX stay offload-backed deliberately.**
The reasoning per target is above.  illumos's event-port path
(`SIGEV_PORT` to `PORT_SOURCE_AIO` on the loop's existing port) was
implemented with the illumos host in the loop (the bring-up surfaced an
EINVAL from a stack-local `port_notify_t`, fixed by heap-allocating the
notify and aiocb in `struct sol_aio` so they outlive the async call) and
passes the full suite there.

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

**Re-measurement (2026-11-06, libxtc 2.2 development tree 6bc97793):**
Windows 11 Pro on an 8-core ARM64 laptop-class host, MSVC 18 (VS
2026), IOCP backend, `bench_win_scale 30000`, three runs each; the
median run, spawns/s:

| loops | native ARM64 | x64 under emulation |
|------:|-------------:|--------------------:|
|     1 |         62 K |                48 K |
|     2 |        111 K |                64 K |
|     4 |    **135 K** |            **95 K** |
|     8 |        118 K |                78 K |

Every run: `spawn_ok == done`, `fail = 0`; run-to-run spread under 9%.
The shape is the one below on a different CPU, OS and compiler: the
peak is at 4 loops and 8 loops (every core) is 13-18% lower.  The x64
column runs through Windows' x64 emulation, so it shows the shape, not
an x64 speed.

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
   `DeleteFiber` belong to the task cleanup that runs at
   `xtc_loop_destroy` (destroying both places double-freed the fiber).
   On the fcontext and ucontext substrates `__xtc_coro_step` calls
   `__coro_release_stack` on the spot, so a finished coroutine's two
   mappings go back to the thread's stack pool at once and only its task
   and coro structs wait for the loop.  Fixed in coro_winfiber.c:
   CreateFiberEx now commits only a
   small initial 16 KiB and lets the OS grow the stack up to a >= 1 MiB
   reserve, so the commit charge is proportional to actual stack use;
   800 K x 16 loops now completes done==total.  Giving Windows the early
   release the other two substrates have would still be an improvement,
   and it needs the fiber's lifetime moved off the task cleanup first.

A Seastar/Tokio comparison on Windows is unblocked and deliberately not
run: it is a benchmark the project would like to have, not a defect.  It
wants message-throughput and tasks-per-second workloads added to
bench_win_scale.c plus host time, and the spawn curve above already
answers the question that blocked the Windows work (whether the
substrate scales at all).  POSIX scalability was measured at scale
(cloud Phase B, 192 vCPU); the Windows curve above is the first
cross-platform datapoint.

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

**Targets remaining:** none for this file.  The call-after-stop timing
edge is closed by `test/sim/test_sim_svr_stop_race.c` (2.4), which uses
the simulator as the scheduler-ordering harness the edge needs: a
stopper proc sleeps a seeded number of ticks and then calls
`xtc_svr_stop`, so across seeds the stop lands before a call, between
calls, and after them all.  A call racing a stop may be served or
refused -- both are correct, and the sweep requires both to happen or it
fails as vacuous -- but the test forbids the third outcomes: a reply the
handler never produced, an applied update whose reply was lost, or a
call that neither replies nor errors.  It checks per seed that the
handler count equals the reply count, that no call vanished, and that
the server's accumulator moved only for replied calls.  Planted bug 160
(SVR_STOP_LOSTREPLY) is the negative control, caught at seed offset 1
and pinned in `test/sim/corpus/seeds.txt`.

## io_common.c coverage

**Status:** closed for the allocation-failure edges.  The four
`io.init.*` fault-injection
points (calloc/pipe/fcntl/backend fail) cover the init failure paths,
`/io/null_guards` and `/io/wakeup_roundtrip` (test/coverage/
test_fault_inject.c) cover the NULL rejections and the live wakeup
round-trip, and `/io` in test/coverage/test_oom_sweep.c (2.4) covers the
per-backend create/register/poll/del allocations with the destroy
checked for leaks: it fails the Nth
allocation of the sequence for N = 1, 2, ... and asserts for every N
that the call returns an error rather than a half-built object, and that
nothing allocated during the step is still live after the destroy.
The registry grows by two fds there, so the capacity-growth path past
the initial grow is covered on io_uring only
(`/m2/io_register/R7_overflow_no_leak`), not per backend.

That sweep is per-backend by construction, since it runs whatever
backend the build selected and logs which: io_uring sweeps 7
allocations, select 5, poll 4, epoll 1 -- the spread is the point,
because epoll and io_uring keep a kernel object while poll and select
keep the whole fd registry on the heap and grow it.  All four are clean,
and ASan over the same case is clean.  Checked that it would notice: a
build whose poll `__xtc_io_backend_fini` drops the `io->pfds` free fails
it at allocation #3 with `leaked=1`.

The ENOMEM half is what that sweep is; there is no EAGAIN half in fini.
`__xtc_io_backend_fini` returns `void` on every backend and makes no
failable call (`close`, `__os_free`, `pthread_mutex_destroy`,
`io_uring_queue_exit`), so a transient-failure corner cannot exist
there.  The backends' real `XTC_E_AGAIN` corner is io_uring's SQ-full
path, which `io.uring.sq_full` already drives in
`/m2/io_register/R7_overflow_no_leak`: 64 arms and 64 cancels all
deferred, with live, zombie and pending counts asserted back to zero.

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

The `macos` GitHub Actions job (macos-latest on arm64 and
macos-15-intel on x86-64) builds and
runs the full C munit suite every commit -- kqueue backend, fcontext
substrate, GCD dispatch semaphores.  Standing it
up fixed six real portability bugs (Darwin feature macro, rwlock
storage size, unnamed semaphores, _SC_NPROCESSORS_ONLN, hardcoded -lrt,
lrlock slot reclamation teardown order).


## Apple Silicon (macOS arm64): now defaults to the fcontext substrate

**Status:** RESOLVED for Apple Silicon as of 1.23.x -- macOS/arm64 now
defaults to the hand-written fcontext coroutine substrate, closing the
per-switch performance gap.  macOS *x86-64* used ucontext until main
gained a Mach-O x86-64 fcontext (the entry named above), and
involuntary preemption remains Linux-only everywhere on macOS (see
below).

`src/os/asm/fctx_aarch64_aapcs_macho.S` provides the AAPCS64
make/jump_fcontext in the Mach-O assembler dialect (leading-underscore
symbols, `.p2align`, no ELF-only directives), byte-identical in register
discipline to the ELF variant.  `src/inc/coro_select.h` selects it as
the default on macOS (equivalent to `-DXTC_CORO_FORCE_FCTX`); build with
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

**Done since.**  A macOS x86-64 Mach-O fcontext variant was left out
here on the grounds that the ucontext path was correct and only
slower.  It was not correct: `swapcontext` on macOS sets every
thread's signal mask (see "on a macOS ucontext build every fiber
switch blocks every signal in every thread" above), and the variant
now exists.

**Deliberately not done.**  A GCD dispatch-timer or kqueue
`EVFILT_TIMER` per-worker tick to give Phase-2 preemption a signal
source on macOS: possible, and
tracked in PLAN.md, but it is a substitute for a primitive the OS does
not offer rather than a fix to something broken.  It does not change
correctness, and the cooperative fallback is honest about what it does.


## sqlxtc multi-thread load test flakes on the macOS CI runner

**Status:** HISTORICAL (measured clean; 0 failures in 188 executions).
The `sqlxtc multi-thread load` CI step
(`examples/06_sqlxtc/test/test_sqlxtc_mt.sh` ->
`test_sqlxtc_concurrent.py`, N clients * M queries against a shared
server on a plain `CREATE TABLE`) failed once on the macOS runner with
all clients timing out and `server CRASHED under multi-loop load
(cores=3)`, then passed on re-run with no code change; the 5 preceding
commits' macOS jobs were green.

A survey of the last 200 CI runs (2026-09-10 to 2026-11-27) found the
step executed 188 times and failed none of them.  The macOS job itself
failed 11 times in that window, every one of them at an earlier step
(10 at `Check (full C + shell suite)`, one at `actions/checkout`), which
leaves the MT-load step reported as `skipped`.  The one observed failure
predates the window: its commit no longer exists in either repository's
history.

If it ever returns, the suspect path is the VDBE/connection handling
under concurrent load (the test table is NOT xstore-backed, so it never
reaches the vexec fast path), and the shape would be the multi-loop
cross-thread timing sensitivity seen elsewhere on the macOS/kqueue
runner.  Re-run the job (`gh run rerun <id> --failed`) and judge by the
other jobs; a failure that survives a re-run is a real concurrency
regression and must be chased.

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
(unchanged fire-and-forget behaviour).  Since 2.2 the three names are
deprecated: `xtc_slab_pressure_create()` returns the handle and
`xtc_slab_pressure_destroy()` releases it.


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
library's own epoll coverage is per-commit on GitHub (the sched-policy,
tsan-fibers, valgrind and riscv64-qemu jobs each configure
`--with-io-backend=epoll`); this example's epoll runs are by hand.  Kept
in this document (rather than deleted) so the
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
job (arm64 and x86-64) builds and runs the full C suite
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

