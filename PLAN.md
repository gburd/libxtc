# XTC -- Design Plan (Revision 4)

**Status (2026-09, v1.49.2):** HISTORICAL DESIGN DOCUMENT.  This is
Revision 4 of the original design plan; it is kept for the architecture
rationale and the worked examples, NOT as a to-do list.  The library is
IMPLEMENTED and shipping: everything M0-M17 below is built and tested
(see (S)9).  Where a section still reads in the future tense ("we
will..."), read it as "we did"; sections with dated STATUS notes reflect
the current tree.  New work since this revision is tracked in the release
history and (S)19, not here.

READ (S)18.1's 2026-09 STATUS NOTE BEFORE RELYING ON THE ABI PROMISE IN
THIS DOCUMENT.  Several mechanisms this plan describes as the enforcement
for that promise (`dist/s_abi`, `dist/pubdef.in`, `test/compat/`,
per-symbol `.symver`, capability strings) were never built, and the
promise itself is already broken by struct growth -- measured, with two
structs having fields INSERTED rather than appended.  A design plan that
describes intended mechanism reads as if it were current status, which is
exactly how this went unnoticed; where this document and the tree
disagree, THE TREE WINS and docs/KNOWN_ISSUES.md is the honest status.

Revision 4 adds the full lock subsystem ((S)13) -- LRLock (an xtc_lrlock
implementing the left-right concurrency technique of Jon Gjengset
(<https://github.com/jonhoo/left-right>); see the attribution in (S)2), LWLock, a BDB-style lock manager
+ deadlock detector with all victim policies from `~/ws/libdb`,
incremental waits-for graph from `~/ws/noxu`, BDB nine-mode lock
lattice with intent locks and a promotion ladder, resource caps,
tiered testing/benchmarking/scalability/exhaustion plan -- plus a
worked SQL-query traversal end-to-end through the runtime ((S)14) so
you can see every primitive at work in one place.

Revision 3 incorporated the PostgreSQL multithreading working-group
roadmap (v20 foundation, v21 cutover) -- every item on that list has a
first-class xtc primitive -- plus: rename `ev` -> `evt`, `xtc_ans` ->
`xtc_svr`, the `dist/s_async` prototype-generation tool, explicit
`xtc_yield()` for opt-in cooperative scheduling, RCU and LRLock
additions, a function-call GUC-shaped config API, per-loop logging,
and libc thread-safety wrappers (uselocale, strerror_r, getopt_long,
dlerror, getenv/setenv).  See (S)14 for the explicit mapping from the
PG threading workplan to xtc primitives.

Revision 2 introduced: layer renames, the corrected execution model
(shared-nothing threaded async event loop, *not* "backends as threads"),
the broadened platform matrix matching PostgreSQL 18/19, configure-time-
only backend selection, libumem-inspired memory ownership, coroutine
support via Duff's device, and the answer to the `async()/await()`
syntax question (see (S)12).

`xtc` is a C library that provides Tokio-style asynchronous concurrency
for C, drawing from Seastar (per-CPU shared-nothing reactors) and from
the Erlang BEAM / OTP (lightweight processes, mailboxes, supervision,
selective receive).

The execution model is **a fixed pool of shared-nothing OS threads
(default: one per CPU, configurable up or down) that run an async event
loop**.  Database requests, timers, periodic tasks, and I/O completions
are all *async events* multiplexed onto this thread pool.  Forked
processes exist only for backwards compatibility with PostgreSQL
features that demand process isolation; they host exactly one event
loop apiece.

The ultimate consumer is a threaded PostgreSQL.

---

## 0. Guiding Principles

1. **Layered, with sharp interfaces.**  Each layer can be unit-tested
   in isolation and replaced (e.g. swap io_uring for kqueue, swap the
   work-stealing deque for a lock-free MPMC queue) without rewriting
   anything above it.
2. **Shared-nothing by default, shared-cautiously where required.**
   One event loop per OS thread (Seastar shape).  Each task is owned
   by exactly one event loop.  Cross-loop communication is via
   explicit channels, mailboxes, or shared-buffer handles -- never
   raw shared mutable state.
3. **High speed, low overhead, predictable p99.**  Bounded queues,
   fixed allocation pools per loop, hierarchical timer wheels, no GC,
   no implicit locks on the steady-state path, NUMA-aware steal order.
   The p99 target is the *primary* benchmark; we will reject
   throughput wins that worsen tail latency.
4. **The C programmer's API is synchronous-looking, preemption-tolerant,
   cooperatively *capable*.**  Tasks run preemptively under the event
   loop's scheduler (the loop is free to switch tasks at any await
   point and, when fibers are in use, between fiber switches).  Code
   that wants strict cooperative semantics -- no scheduler interleaving
   between explicit yields -- uses `xtc_yield()` and the
   `XTC_COOP_REGION { ... }` block.  We provide `dispatch + wait`,
   `send + receive`, `future/promise` continuations, **and** a
   `async()`/`await()` macro pair built on stackful fibers (default) or
   Duff's-device coroutines (constrained environments).  See (S)12.
5. **No hidden state in hot paths.**  Errors are returned explicitly
   (BDB/DBSQL convention: `int` return, out-params for results).
   `errno` and Win32 `GetLastError` are wrapped at L0 boundaries; the
   stable `xtc_err` enum is the only error currency above L0.
6. **Conventions match BDB/DBSQL.**  Internal symbols are `__xtc_*`
   or `__os_*`; public symbols are `xtc_*`.  Sources live under
   `src/` organised by subsystem; build automation lives under
   `dist/`; out-of-source builds are enforced.
7. **Configure-time selection of backends, never runtime.**  Whether
   we use io_uring vs epoll vs kqueue vs IOCP vs poll, whether we
   use threads vs protothread-only, whether we have NUMA support
   -- all decided at `./configure` / `meson setup` time, baked into
   the binary as `XTC_HAVE_*` macros.  No vtables on the hot path.
   No surprise behaviour shifts between hosts.
8. **Graceful degradation.**  On the most constrained platform we
   support, xtc must still work -- single OS thread, `poll(2)` only,
   green threads via Duff's-device protothreads (the model from
   `~/ws/pt`).  All higher-layer APIs (mailboxes, supervisors,
   `dispatch`/`reply`) keep working; only the parallelism vanishes.
9. **C dialect = C11**, the floor PG18 raised and PG19 inherits.
   No GNU extensions in public headers; in `.c` files extensions
   are allowed when guarded by feature macros.

---

## 1. Why Tokio + Seastar + BEAM

| Aspect | Tokio (Rust) | Seastar (C++) | BEAM / OTP (Erlang) |
|---|---|---|---|
| Execution model | M:N work-stealing scheduler | Per-core shared-nothing reactor | Per-scheduler queues + work-stealing |
| I/O | `mio` epoll/kqueue/IOCP/io_uring | epoll, io_uring, AIO, DPDK | epoll/kqueue/IOCP, drivers |
| Unit of work | `Future` (poll, state machine) | `future<T>` + continuation | Process (PID, isolated heap, mailbox) |
| Inter-task comms | mpsc/oneshot/broadcast/watch | queue, semaphore, foreign-shard submit | `!`/selective `receive`, gen_server |
| Cancellation | `Drop` of the future | `abort_source`, `gate` | Linked exits, monitors |
| Faults | `Result<T,E>`; panic = death | C++ exceptions in continuations | Supervision, "let it crash" |
| **What we steal** | Future state machines + waker model + channel taxonomy | **Per-CPU reactor + foreign-shard submit + `gate`/`abort_source`** | **Mailbox + selective receive + monitors/links + supervisor** |

Concretely:

- **Scheduler shape**: Seastar (per-thread reactor, owned tasks),
  with a Tokio-style work-stealing escape valve when a reactor is
  idle and has no local work.  Stealing is opt-in and **off** in
  the strict-Seastar build (`--disable-work-stealing`).
- **Task abstraction**: closest to a BEAM process -- identity (PID),
  mailbox, links, monitors, optional supervisor.  Internally
  scheduled cooperatively as a Tokio-like state machine.
- **Channel taxonomy**: Tokio's -- `oneshot`, `mpsc`, `mpmc`,
  `broadcast`, `watch`.
- **wterl `async_nif.h`** is the closest existing C art for the
  dispatch ergonomics: a request goes in, a worker picks it up, a
  reply comes back.  We modernize the queue with a Chase-Lev / ST3
  work-stealing deque.

---

## 2. Layering

Six layers; lower layers know nothing of upper layers.  Each layer has
its own subdirectory, its own internal header, and its own munit +
hegel test binary.

```
+---------------------------------------------------------------------+
|----------------------------------------------------------------------|
| L4  orc/  "Orchestration": supervisors, xtc_svr (gen_server),       |
|           xtc_fsm (gen_statem), xtc_app, xtc_reg                    |
|----------------------------------------------------------------------|
| L3  ptc/  "Processes / Threads / Channels": PIDs, mailboxes (with   |
|           selective receive), links, monitors, channels, futures,   |
|           sync primitives (incl. RCU, LRLock), dispatch()/reply(),  |
|           async()/await(), xtc_yield(), xtc_log, xtc_cfg            |
|----------------------------------------------------------------------|
| L2  evt/  Event loop: per-thread reactor, run queues, work-         |
|           stealing deque, task lifecycle, wakers, timer wheel,      |
|           coroutine substrate (fiber + Duff's-device)               |
|----------------------------------------------------------------------|
| L1  io/   Pollable I/O abstraction: epoll/kqueue/IOCP/io_uring/     |
|           poll wrapper, async file/socket/timer registration        |
|----------------------------------------------------------------------|
| L0  os/   __os_*: threads, processes, shm, mmap, mutex, atomics,    |
|           time, file ops, signals, errno->xtc_err mapping, allocator |
|           hook, TLS, CPU/NUMA topology, dynamic loading, RNG        |
\----------------------------------------------------------------------+
```

Renames vs Revision 1: `rt/` -> `evt/`, `proc/` -> `ptc/`, `otp/` -> `orc/`.
Revision 3 renames: `xtc_ans` -> `xtc_svr` (generic server).

### 2.1 L0 -- `os/` (the `__os_*` layer)

Pure portability shim, modeled on BDB/DBSQL's `src/os/` and `os_ext.h`.
Functional groups, one `os_*.c` file per:

| File | Surface |
|---|---|
| `os_alloc.c` | `__os_malloc`, `__os_calloc`, `__os_realloc`, `__os_free`, `__os_strdup`, `__os_aligned_alloc` |
| `os_atomic.c` | `__os_atomic_load/store/cas/fetch_add/fence`, `__os_pause`, `__os_yield_cpu` |
| `os_thread.c` | `__os_thread_create/join/detach/yield/self`, `__os_setname` |
| `os_tls.c` | `__os_tls_create/get/set/destroy` |
| `os_mutex.c` | `__os_mutex_*`, `__os_rwlock_*`, `__os_cond_*`, `__os_sem_*`, futex/`WaitOnAddress` fast paths |
| `os_proc.c` | `__os_fork`, `__os_spawn`, `__os_waitpid`, `__os_pidfd` |
| `os_shm.c` | `__os_shm_open/unlink/map/unmap`, `__os_mmap`, `__os_madvise` |
| `os_dyn.c` | `__os_dlopen/dlsym/dlclose` |
| `os_time.c` | `__os_clock_mono`, `__os_clock_real`, `__os_jtime`, `__os_sleep`, `__os_sleep_ns` |
| `os_file.c` | `__os_open/close/read/write/pread/pwrite/fsync/falloc/unlink/rename/stat` (synchronous; async wrapper in L1) |
| `os_dir.c` | `__os_mkdir/readdir/rmdir` |
| `os_net.c` | `__os_socket/bind/listen/accept/connect/send/recv/setsockopt` |
| `os_signal.c` | `__os_sig_block/unblock/wait/handler`, `__os_signalfd`, `__os_kqueue_signal` |
| `os_cpu.c` | `__os_ncpus`, `__os_cpu_affinity_set/get`, `__os_numa_node`, `__os_numa_distance`, `__os_cacheline_size` |
| `os_rand.c` | `__os_rand_bytes` |
| `os_errno.c` | `__os_get_errno`, `__os_set_errno`, `__os_strerror_r`, `__os_err_to_xtc`, Win32 `GetLastError` translation |
| `os_globals.c` | Cross-platform wrapper for shared globals and function-local statics -- see (S)4.3 |
| `os_locale.c` | `__os_uselocale`, `__os_newlocale`, `__os_freelocale` -- replaces the bare `setlocale()` PG must escape from |
| `os_env.c` | `__os_getenv`, `__os_setenv` -- guarded; the only place a thread can read the environment safely |
| `os_dl.c` | `__os_dlerror_r` -- thread-safe `dlerror()` replacement |
| `os_getopt.c` | `__os_getopt_long` -- thread-safe `getopt_long` replacement |

Every `__os_*` returns `int` (0 on success, negative `XTC_E_*` on
failure), out-params for results.  The public-internal header is
`src/inc/os_ext.h`, generated by `dist/s_include` from `PUBLIC:`
markers -- exactly the DBSQL pattern.

**libc coverage:** glibc, musl, MSVC's UCRT, Solaris/illumos libc,
AIX libc, *BSD libc, macOS libc, MinGW.  Every `os_*.c` has a
preprocessor-gated implementation per libc family; the `dist/aclocal`
probes pick which to compile.

**Thread-safety wrappers.**  The four most painful libc surfaces
for a threaded server (already on the PG threading workplan) live
in L0 by design:

- `setlocale()` is global; we expose only `__os_uselocale()` /
  `__os_newlocale()` and **forbid** `setlocale` outside
  `os_locale.c` (lint).  Matches Jeff Davis's `uselocale` plan.
- `strerror()` is global; we expose only `__os_strerror_r()`.
  Matches Nathan's `strerror_r` plan.
- `getopt_long()` keeps global state; `__os_getopt_long()` is a
  re-entrant replacement.
- `dlerror()` keeps global state; `__os_dlerror_r()` reads it under
  a coordinator lock and returns a copy into a caller-provided
  buffer.
- `getenv` / `setenv` are global and racy; reads are allowed via
  `__os_getenv()` (returns a copy under a one-shot snapshot lock),
  writes are forbidden after `xtc_app_start()` returns (lint +
  runtime assert).

A `dist/s_signals` lint verifies no source file outside
`os_signal.c` calls `signal()`, `kill()`, `sigaction()`, etc.

### 2.2 L1 -- `io/` (the polling/notification engine, "mio")

Pluggable I/O backends behind a single API.  **Configure-time
selection only** -- exactly one backend is compiled in for a given
binary (or, more precisely, the highest-priority backend probed
positive at configure time becomes `XTC_IO_DEFAULT`, and the
second-highest is compiled as a `XTC_IO_FALLBACK` for runtime
*environment* checks like "io_uring disabled by seccomp" -- but this
is still *no runtime backend selection by user code*).

| File | Backend | Notes |
|---|---|---|
| `io_uring.c` | Linux io_uring | Preferred when liburing present and kernel >= 5.19; subsumes PG's `method_io_uring.c` |
| `io_epoll.c` | Linux epoll + eventfd | Default Linux fallback |
| `io_kqueue.c` | *BSD, macOS, DragonFlyBSD | Native timers + signal events |
| `io_iocp.c` | Windows IOCP | Completion-based (different shape; see vtable) |
| `io_solaris.c` | Solaris/illumos `port_create` | Event ports |
| `io_aix.c` | AIX `pollset` | |
| `io_poll.c` | POSIX `poll(2)` | Last-resort fallback, present always |
| `io_select.c` | POSIX `select(2)` | Older systems where `poll(2)` is broken (rare) |

Vtable (compile-time-resolved; no indirect call on hot paths because
exactly one is compiled in):

```c
struct xtc_io_backend {
    int  (*init)(xtc_io *io, const xtc_io_cfg *cfg);
    void (*fini)(xtc_io *io);
    int  (*reg_fd)(xtc_io *io, int fd, uint32_t interest, void *tag);
    int  (*mod_fd)(xtc_io *io, int fd, uint32_t interest, void *tag);
    int  (*del_fd)(xtc_io *io, int fd);
    int  (*submit)(xtc_io *io, const xtc_io_op *op);     /* completion-style */
    int  (*poll)(xtc_io *io, xtc_io_event *out, int max, int timeout_ns);
    int  (*wakeup)(xtc_io *io);                          /* cross-thread kick */
};
```

The default and fallback are picked by the L1 dispatch macros at
preprocess time so the compiler inlines the chosen backend's
functions directly.  No runtime branch on a function pointer for
`reg_fd`/`poll`/etc. on the steady-state path.

### 2.3 L2 -- `evt/` (event loop / scheduler)

Heart of the runtime.  One **event loop** per OS thread; loops are
collected into an **executor**.

Key types:

- `xtc_task` -- a state-machine continuation.  Function pointer +
  state word + small inline context + waker.  Modeled on Tokio's
  `Harness`.
- `xtc_waker` -- `(loop*, task_id)` capable of being signaled from
  any thread; signaling re-queues the task on its owning loop.
- `xtc_loop` -- owns: an `xtc_io`, a local LIFO slot, a local FIFO
  run queue, a Chase-Lev / ST3 work-stealing **deque**, a
  hierarchical timer wheel, a remote-submission MPSC inbox.
- `xtc_exec` -- owns N loops, the global injector queue, the
  park/unpark coordinator, the shutdown gate.

Scheduling rules (Tokio / Go inspired):

1. Next-task order: LIFO slot -> local FIFO -> global injector
   (every 61st tick) -> steal from another loop's deque (NUMA-near
   first) -> block on `xtc_io.poll()`.
2. **Hierarchical timer wheel** (6 levels x 64 slots, Linux-style)
   drives all timeouts.  No per-task heap; O(1) insert and tick.
3. A task that yields to I/O parks itself by registering its waker
   with the I/O backend; the backend's `poll()` returns ready tags
   and the loop re-queues the corresponding tasks.
4. Cross-loop wake = MPSC push to target loop's inbox + a `wakeup()`
   call to its I/O backend (eventfd / NT keyed event /
   `IORING_OP_MSG_RING`).
5. **Loops are pinned to cores** (Seastar default), with NUMA-aware
   steal ordering (only steal from same-NUMA-node loops first).

Tasks are reference-counted with bit-stealing on the state word
(running/scheduled/complete/cancelled/joinable/notified) -- Tokio's
trick.

#### 2.3.1 Coroutine substrate

L2 also provides three coroutine flavours, each available
independently at configure time:

1. **`evt_fiber.c`** -- stackful fibers via `boost.context`-style asm
   (we ship the small per-arch `make_fcontext`/`jump_fcontext`
   under `src/os/asm/`).  Used for `async()`/`await()` macros.
   Stack size configurable; default 64 KiB with guard page.
2. **`evt_pt.c`** -- Duff's-device protothreads, vendored from
   `~/ws/pt`.  Used on platforms with no fiber asm support and
   for the strict-degraded build.  Locals must be lifted into the
   task struct (the protothread tax).
3. **`evt_ucontext.c`** -- fallback using POSIX `ucontext.h` for
   any architecture our fiber asm doesn't yet cover.  Slow, but
   universal on Unix.

Configure decides which is `XTC_COROUTINE_DEFAULT`.  See (S)12 for
the precise relationship between coroutines and `async()/await()`.

#### 2.3.2 Yielding (cooperative opt-in)

The scheduler is free to interrupt a task at any await point.  Code
that wants strict cooperative semantics -- "do not let any other task
run in this region" -- uses one of:

```c
/* Single yield point -- explicitly invite a reschedule */
xtc_yield();

/* Fenced region -- no preemption between Begin and End even if the
   scheduler would otherwise pick a higher-priority task.  Cheap:
   sets a per-task flag the loop checks at task-boundary points. */
XTC_COOP_REGION {
    /* ... long compute, no await calls allowed by the lint ... */
}
```

`xtc_yield()` is the BEAM `erlang:yield()` analogue: a manual
reduction-counter trip to give other tasks a turn.  It is *not* the
default model -- most code is event-driven and yields naturally at
`await`.  But for tight CPU-bound loops inside a task that should
still cooperate, it is the right primitive.

### 2.4 L3 -- `ptc/` (Processes / Threads / Channels)

Where the C programmer lives.  Three intertwined abstractions:

#### 2.4.1 Futures and promises

```c
xtc_future_t  *fut;
xtc_promise_t *prom;
xtc_future_new_pair(&prom, &fut);
xtc_promise_set(prom, value, status);
int rc = xtc_future_await(fut, &out);    /* in a task: cooperative */
int rc = xtc_future_wait (fut, &out, timeout_ns); /* on main thread */
```

Combinators: `xtc_future_then`, `xtc_future_map`, `xtc_future_when_all`,
`xtc_future_when_any`, `xtc_future_with_timeout`.

#### 2.4.2 Processes (BEAM-style)

```c
xtc_pid_t pid;
xtc_proc_spawn(&pid, my_entry, arg, &opts);  /* opts: link, monitor, mailbox cap */
xtc_send(pid, msg, len);                     /* async */
xtc_recv(&msg, &len, timeout_ns);            /* selective via match fn */
xtc_link(pid);
xtc_monitor_t m; xtc_monitor(pid, &m);
xtc_exit(pid, reason);
```

A process here is a *task with identity*: PID, mailbox (unbounded
MPSC of opaque envelopes), optional name in `xtc_reg`.  Tasks that
don't need a mailbox use the future API at zero overhead.

**Selective receive** is the BEAM-distinguishing semantics: receiver
supplies a match function; non-matching envelopes are skipped (kept
in arrival order in a save queue) until a match arrives or the
timeout fires.  Implemented with the BEAM's save-queue optimization
so successive receives don't re-scan from the head.

#### 2.4.3 Channels (Tokio taxonomy)

| Channel | Senders | Receivers | Buffering |
|---|---|---|---|
| `xtc_oneshot` | 1 | 1 | 1 slot |
| `xtc_mpsc` | many | 1 | bounded or unbounded |
| `xtc_mpmc` | many | many | bounded |
| `xtc_broadcast` | many | many (each gets every msg) | ring, lossy on slow consumer |
| `xtc_watch` | many | many (each only sees latest) | 1 slot |

#### 2.4.4 Synchronization

- `xtc_mutex`, `xtc_rwlock` -- async, fair, parking.
- `xtc_semaphore` -- counting; backpressure currency.
- `xtc_notify` -- Tokio `Notify` (one-shot wake of any waiter).
- `xtc_barrier` -- N-task rendezvous.
- `xtc_gate` -- Seastar `gate`: tracks outstanding ops for drain.
- `xtc_abort_source` / `xtc_abort_token` -- Seastar structured
  cancellation; replaces ad-hoc "stop" booleans.
- `xtc_rcu` -- read-copy-update for read-mostly graph data; matches
  the PG `pg_rcu.h` proposal (relcache/syscache invalidation as the
  first user).  Epoch-based reclamation; readers are wait-free.
- `xtc_lrlock` -- a left-right lock: wait-free reads via two-copy
  publish/swap.  The left-right concurrency TECHNIQUE is Jon Gjengset's
  (<https://github.com/jonhoo/left-right>); `xtc_lrlock` is a C
  implementation of it (adapting
  it to the runtime's mutex/oplog).  Designed for ProcArray-style
  snapshot, replication-slot xmin array, buffer-mapping hash table.
  Writer side uses an inner `xtc_mutex` (per the RFC's revision
  to use LWLock-style instead of spinlock); oplog is pre-allocated
  at construction; drain-wait uses `xtc_notify` with proper wait
  events.
- `xtc_lwlock` -- partition-friendly counting lock, the LWLock
  analogue.  Tranches and partition arrays are first-class.
  Re-benchmarked specifically under threaded-mode contention
  before promoting any PG subsystem onto it.

#### 2.4.5 Logging (`xtc_log`)

A per-loop ring-buffered logger that drains to a single writer
task.  No global lock on the hot path; no torn lines under high
concurrency.  Per-task `errcontext` chain (matches the PG
requirement that `errcontext` go per-thread).  Pluggable sinks:
stderr, file, syslog, journald, Windows event log, PG `elog`
bridge.

#### 2.4.6 Configuration (`xtc_cfg` -- function-call GUC API)

A function-call config API designed for the threaded-PG
"GUC table = address of a global" replacement:

```c
bool        b   = xtc_cfg_get_bool   ("work_mem_warn_on_full");
int64_t     n   = xtc_cfg_get_int64  ("work_mem");
double      d   = xtc_cfg_get_double ("random_page_cost");
const char *s   = xtc_cfg_get_string ("timezone");
int         e   = xtc_cfg_get_enum   ("track_activity", &enum_meta);

xtc_cfg_set_int64("work_mem", new_value, XTC_CFG_SOURCE_SESSION);
```

Type-dispatched backing store (matching the PG plan):

- **Booleans** -> `sparsemap` (we already have one in `~/ws/sparsemap`).
- **Integers / enums** -> indexed array keyed by registered ID.
- **Strings** -> hash table; values owned by per-loop arena.
- **Doubles** -> indexed array, atomic 64-bit load/store.

Hot-path readers (`xtc_cfg_get_int64("work_mem")` in an inner
planner loop) compile to a single load via a per-call-site cached
ID -- see (S)6.4 for the prototype-generation tool that emits the IDs.

Sources are typed (`SOURCE_DEFAULT`, `SOURCE_FILE`, `SOURCE_SESSION`,
`SOURCE_OVERRIDE`) so PG's GUC source-precedence semantics survive
the migration.

#### 2.4.7 Dispatch / reply (lowercase, the new spelling)

For C callers that don't want to think about futures, the wterl-style
sugar:

```c
dispatch(my_op, args, {
    /* worker body -- runs on whichever loop picks this up */
    int r = do_work(args);
    reply(0, r);
});
/* caller side: */
int rc = xtc_call(my_op, &args, &result, timeout_ns);
```

Under the hood `dispatch()` declares a one-shot process whose
mailbox is replaced by a `xtc_oneshot`; `xtc_call` is
`xtc_future_wait`.  See (S)12 for how `dispatch()` and
`async()`/`await()` relate.

### 2.5 L4 -- `orc/` (orchestration)

OTP's actually-novel contribution -- supervised process trees with
declared restart strategies.

| Symbol | Erlang/OTP analogue | Purpose |
|---|---|---|
| `xtc_supervisor` | `supervisor` | Children + strategy + restart intensity |
| `xtc_svr` | `gen_server` ("generic **s**er**v**e**r**") | Callback module pattern for stateful services |
| `xtc_fsm` | `gen_statem` ("finite **s**tate **m**achine") | State-machine variant |
| `xtc_app`  | `application` | Root supervisor + lifecycle hooks |
| `xtc_reg`  | process registry | Name -> PID lookup |

Strategies: `one_for_one`, `one_for_all`, `rest_for_one`,
`simple_one_for_one`.  Restart intensity = max-restarts-per-window
before the supervisor itself exits up the tree.

`xtc_svr` is a struct of function pointers (`init`, `handle_call`,
`handle_cast`, `handle_info`, `terminate`) plus opaque state.
`xtc_fsm` adds state IDs and per-state handler tables.

`xtc_reg` is a per-executor concurrent hash table with epoch-based
reclamation, so steady-state `whereis` is lock-free.

---

## 3. Platform matrix (matches PG18/19 supported-platforms)

xtc must build and pass its full test suite on every platform PG
supports, with identical semantics, **gracefully degrading** to a
single-thread, `poll(2)`-based, protothread-coroutine build on the
most constrained host.

### 3.1 Operating systems (from PG installation.sgml)

- **Linux** (glibc + musl + uclibc): Tier 1
- **Windows** (MSVC UCRT, MinGW-w64): Tier 1
- **FreeBSD, OpenBSD, NetBSD, DragonFlyBSD**: Tier 1
- **macOS** (recent Xcode): Tier 1
- **Solaris, illumos**: Tier 1
- **AIX**: UNSUPPORTED / off the roadmap.  (An AIX/ppc64 OS-layer port
  exists in-tree and compiles, but AIX is never built or run in CI, has
  no runtime verification, and carries no support commitment -- see
  docs/KNOWN_ISSUES.md "AIX: not a supported target".  The original
  Tier-2 plan was retired: AIX is ppc64-only, its media is licensed,
  PostgreSQL itself dropped AIX in v16, and emulating it under QEMU/TCG
  is impractical for a reliable CI gate.)

### 3.2 CPU architectures

x86-64, x86, ARM64, ARM (32), PowerPC (BE/LE, 32/64),
S/390x, SPARC (v9), MIPS (BE/LE), RISC-V 64.  Big-endian and
little-endian, 32-bit and 64-bit variants.

The fiber assembly (`src/os/asm/`) ships hand-written
`make_fcontext`/`jump_fcontext` for: x86-64-sysv, x86-64-ms,
x86-sysv, x86-ms, aarch64, arm-eabi, ppc64le, ppc64-elfv1,
s390x, sparc64, mips64, riscv64.  Architectures we don't have
asm for fall through to `os_ucontext.c`; if even that's missing,
the build automatically uses the protothread coroutine model.

### 3.3 Compilers

- gcc >= 11
- clang >= 13
- MSVC >= 2019 (cl.exe + clang-cl)
- IBM XLC / OpenXLC (AIX)
- Sun/Oracle Studio cc (Solaris)
- Intel ICC (best-effort)

Every C11 atomic, alignment, and threading feature has a fallback
keyed by `__STDC_NO_ATOMICS__` / `_MSC_VER` / etc.

### 3.4 libc families

glibc, musl, UCRT (MSVC), MinGW UCRT, Solaris/illumos libc, AIX
libc, FreeBSD libc, NetBSD libc, OpenBSD libc, DragonFlyBSD libc,
macOS libc (Apple).  Each `os_*.c` is preprocessor-gated per family
where surfaces differ (`getrandom` vs `arc4random` vs
`RtlGenRandom`; `signalfd` vs `kqueue EVFILT_SIGNAL` vs
`SetConsoleCtrlHandler`; `pthread_setname_np` flavours; etc.).

### 3.5 Buildfarm parity

CI must include containers/VMs that mirror as many PG buildfarm
animals as we can practically host: the Linux glibc/musl matrix,
FreeBSD/OpenBSD/NetBSD images, an illumos image (OmniOS), Windows
MSVC, Windows MinGW, macOS GitHub runner, and an AIX image when
available.  A subset (Linux x86-64 glibc, Linux aarch64 musl,
FreeBSD amd64, Windows MSVC, macOS arm64) is the *gate* on every
PR; the rest run nightly.

### 3.6 Degradation ladder

Build-time decision tree (executed by `dist/configure` and `s_meson`):

```
1. Have C11 atomics + threads?       no -> bail with clear error
2. Have a fiber asm for this arch?   yes -> XTC_COROUTINE = fiber
                                     no  -> step 3
3. Have working ucontext.h?          yes -> XTC_COROUTINE = ucontext
                                     no  -> step 4
4. Always available                       XTC_COROUTINE = pt (Duff)
5. Have io_uring?                    yes -> XTC_IO = uring
6. Have epoll?                       yes -> XTC_IO = epoll
7. Have kqueue?                      yes -> XTC_IO = kqueue
8. Have IOCP?                        yes -> XTC_IO = iocp
9. Have Solaris event ports?         yes -> XTC_IO = solaris
10. Have AIX pollset?                yes -> XTC_IO = aix
11. Always available                       XTC_IO = poll
12. Have pthreads or Win32 threads?  yes -> XTC_THREADS = on
                                     no  -> XTC_THREADS = off
                                           (single-loop, pt-coroutines only)
```

The most-degraded build is: single OS thread, `poll(2)`,
Duff's-device protothreads.  Every public API still works; only
parallelism is gone.  This is the floor we promise.

---

## 4. Memory: ownership-aware, libumem-inspired

Memory management combines three ideas:

1. **PG-style memory contexts** -- hierarchical scopes, "free the
   whole subtree" semantics.  Already a model PG developers know.
2. **libumem slabs** -- per-CPU magazines, object caches with
   constructor/destructor callbacks, debug auditing
   (`UMEM_DEBUG=audit,contents,guards`), per-thread caches (PTC).
3. **Ownership domains** -- every allocation has an *owner*: a task,
   a process, a context, or a shared-buffer handle.  Cross-domain
   transfers are explicit (`xtc_buf_transfer(&buf, new_owner)`),
   like Rust's move but enforced at runtime by an ownership tag in
   debug builds.

### 4.1 The allocation API

```c
xtc_alloc_ctx_t *ctx = xtc_alloc_ctx_new(parent, "request-12345");
void *p  = xtc_palloc(ctx, sz);             /* PG-shape: free with ctx */
void *p2 = xtc_pcalloc(ctx, n, sz);
void *p3 = xtc_palloc_aligned(ctx, sz, 64); /* cacheline-aligned */
xtc_pfree(p);                               /* explicit early free */
xtc_alloc_ctx_reset(ctx);                   /* recycle children, keep ctx */
xtc_alloc_ctx_delete(ctx);                  /* free everything */

/* Slab-cached fixed-size objects (libumem shape) */
xtc_cache_t *c = xtc_cache_create(
    "task", sizeof(xtc_task), alignof(xtc_task),
    task_ctor, task_dtor, /*flags=*/XTC_CACHE_PERCPU);
xtc_task *t = xtc_cache_alloc(c);
xtc_cache_free(c, t);

/* Ownership transfer -- explicit, debuggable */
xtc_buf_t *b = xtc_buf_alloc(ctx_a, 4096);
xtc_buf_transfer(b, ctx_b);   /* now owned by ctx_b; ctx_a can't free */
```

### 4.2 Domains

| Domain | Owner | Lifetime |
|---|---|---|
| Per-loop arena | one `xtc_loop` (the `evt_loop`) | forever (recycled per task) |
| Per-task arena | one `xtc_task` | until task completes |
| Per-process context | one `xtc_proc` | until process exits |
| Request context | a `dispatch()` | until `reply()` |
| Shared buffer | refcounted | until last ref drops |
| Global | none | program lifetime |

PG's `MemoryContext` maps directly to `xtc_alloc_ctx_t`; PG's
`ResourceOwner` maps to per-task arena.  Inside a PG backend the
xtc allocator delegates to palloc; outside, it uses
`__os_malloc` / the slab cache.

### 4.3 Shared globals and function-local statics

This is genuinely tricky in a multi-threaded model and we will
provide a *stylized* mechanism rather than letting people scatter
`static` keywords:

- `XTC_GLOBAL(type, name)` -- declares a per-process global.
  Internally a TLS pointer to a heap-allocated cell, initialized
  on first access via a one-shot.  Visible to all loops.
  *Caller is responsible for synchronization*; we provide
  `XTC_GLOBAL_RWLOCK` and `XTC_GLOBAL_ATOMIC` variants.
- `XTC_PERLOOP(type, name)` -- per-event-loop shadow of a global.
  Identical syntax, but each loop sees its own copy.  This is the
  Seastar-style "shard local" pattern; eliminates synchronization
  for loop-local caches/counters.
- `XTC_FN_STATIC(type, name, init)` -- function-local static
  alternative.  Declares a one-shot-initialized static keyed by
  `(__FILE__, __LINE__)`.  Pure replacement for `static T name = init;`
  inside a function, but uses an explicit initialization
  primitive (so init is observably ordered with respect to the
  C11 memory model) and integrates with `xtc_app` shutdown.
- `XTC_PERLOOP_FN_STATIC(...)` -- same but per-loop.
- `XTC_TLS(type, name)` -- bare per-thread storage when neither
  per-loop nor per-process is the right scope.  Wraps
  `_Thread_local` / `__declspec(thread)` / `pthread_key_t` per
  platform.

Discipline: in xtc code itself, **bare `static` and `_Thread_local`
are forbidden outside `os/`**.  All shared/static state goes
through one of the macros above.  A `dist/s_globals` checker
(grep + AST-lite) enforces this in CI.

### 4.4 Debug instrumentation

Same flags libumem uses (`audit`, `contents`, `guards`,
`firewall`), exposed via:

```
XTC_DEBUG_MEM=audit,guards ./your_app
```

Our `os_alloc.c` thin-wraps a vendored libumem build when
`--with-libumem` is passed; otherwise uses jemalloc, mimalloc, or
plain `malloc()` based on what configure finds.  The debug flags
work the same way regardless of the underlying allocator, because
the auditing lives in `xtc_palloc` / `xtc_buf_alloc`, not the OS
allocator.

---

## 5. Cancellation, errors, faults

Three distinct mechanisms, kept distinct:

1. **Cooperative cancellation** -- `xtc_abort_source` raises a flag;
   tasks observe it at `await` points (and at every
   `XTC_CHECK_CANCEL()` macro inside dispatch handlers -- the xtc
   analogue of `CHECK_FOR_INTERRUPTS()`) and unwind cleanly with
   `XTC_E_CANCELLED`.
2. **Errors** -- every public function returns `int` (`0` or
   `XTC_E_*`).  No `errno` reliance.  Error code table in
   `inc/xtc_err.h`.  L0 `__os_errno.c` translates errno/Win32
   `GetLastError` into stable `XTC_E_*` codes; the conversion
   table is the single source of truth.
3. **Process faults** -- a process can `xtc_exit(reason)` or be
   killed by a `SIGSEGV`-class fault caught via a per-loop
   handler running on a `sigaltstack`.  Linked processes get
   `{'EXIT', pid, reason}` envelopes; monitors get
   `{'DOWN', ref, pid, reason}`.  Supervisors decide whether to
   restart.

We do **not** use C++ exceptions, longjmp-from-signal-handler, or
pthread cancellation.  We *do* use `setjmp/longjmp` inside a
single loop thread for the "let it crash" path of supervised
processes -- bounded and well-defined.

### 5.1 Signals

`os_signal.c` provides the only legal way for xtc code to interact
with signals:

- Signals are blocked on every loop thread except a single
  dedicated **signal-handler thread** (pattern PG uses already).
- That thread translates each signal into a `xtc_send` to a
  registered receiver process.  Backends thus see signals as
  ordinary mailbox messages; no async-signal-safety constraints
  apply to handlers.
- On Linux, we use `signalfd` and feed it through L1 directly so
  the signal-handler thread is unnecessary in the common case.
- On *BSD/macOS, `kqueue EVFILT_SIGNAL` does the same job.
- On Windows, `SetConsoleCtrlHandler` and async procedure calls
  drive equivalent mailbox sends.
- `SIGSEGV`/`SIGBUS`/`SIGFPE` are exceptions (handled per-loop
  on `sigaltstack`; trigger the fault path above).

This subsumes PG's `procsignal.c` cleanly.

---

## 6. Build system

Two parallel build systems, single source of truth.  Out-of-source
enforced.  Same shape as BDB/DBSQL.

### 6.1 Repository layout

```
xtc/
|--- README.md
|--- PLAN.md                           <- this document
|--- LICENSE                           <- ISC license (proposed)
|--- dist/                             <- build apparatus
|   |--- configure.ac
|   |--- aclocal/                      <- .m4 probes (io_uring, kqueue, ucontext,
|   |                                   numa, atomics, fiber-asm-arch, libc-family)
|   |--- config.guess, config.sub, install-sh, ltmain.sh
|   |--- Makefile.in
|   |--- xtc.pc.in
|   |--- meson.build.in                <- rendered by s_meson
|   |--- meson_options.txt.in
|   |--- srcfiles.in                   <- single source of truth for file list
|   |--- pubdef.in                     <- public API symbols
|   |--- platforms.in                  <- platform-config matrix
|   |--- s_all                         <- runs all generators
|   |--- s_config                      <- regen autoconf (autoreconf -i)
|   |--- s_meson                       <- regen meson.build from srcfiles.in
|   |--- s_include                     <- regen src/inc/*_ext.h
|   |--- s_async                       <- scan xtc_async() calls, gen prototypes ((S)6.4)
|   |--- s_cfg                         <- scan xtc_cfg_get/set, gen ID table ((S)6.4)
|   |--- s_globals                     <- lint: forbid bare static/_Thread_local
|   |--- s_signals                     <- lint: forbid raw signal/kill outside os_signal.c
|   |--- s_perm
|   |--- s_symlink
|   |--- s_tags
|   |--- s_test                        <- regen test driver lists
|   |--- gen_inc.awk
|   \--- RELEASE
|--- build_unix/                       <- user-created
|--- build_meson/                      <- user-created
|--- src/
|   |--- inc/
|   |   |--- xtc.h                     <- public umbrella
|   |   |--- xtc_int.h                 <- internal umbrella
|   |   |--- xtc_err.h
|   |   |--- xtc_async.h               <- async()/await() macros (see (S)12)
|   |   |--- xtc_async_decls.h         <- GENERATED by dist/s_async (see (S)6.4)
|   |   |--- xtc_cfg_ids.h             <- GENERATED by dist/s_cfg
|   |   |--- os_ext.h, io_ext.h, evt_ext.h, ptc_ext.h, orc_ext.h
|   |   |--- queue.h, hash.h, list.h   <- BSD intrusive containers (vendored)
|   |   \--- pt.h, lc.h                <- protothreads (vendored from ../pt)
|   |--- os/
|   |   |--- os_alloc.c, os_atomic.c, os_thread.c, os_tls.c,
|   |   |   os_mutex.c, os_proc.c, os_shm.c, os_dyn.c, os_time.c,
|   |   |   os_file.c, os_dir.c, os_net.c, os_signal.c, os_cpu.c,
|   |   |   os_rand.c, os_errno.c, os_globals.c
|   |   \--- asm/                      <- fiber make/jump per arch
|   |       |--- fctx_x86_64_sysv.S, fctx_x86_64_ms.asm,
|   |       |   fctx_aarch64.S, fctx_arm_eabi.S,
|   |       |   fctx_ppc64le.S, fctx_s390x.S, fctx_riscv64.S, ...
|   |--- io/
|   |   |--- io.c, io_uring.c, io_epoll.c, io_kqueue.c,
|   |   |   io_iocp.c, io_solaris.c, io_aix.c, io_poll.c, io_select.c
|   |--- evt/
|   |   |--- evt_task.c, evt_waker.c, evt_deque.c, evt_loop.c,
|   |   |   evt_exec.c, evt_timer.c, evt_park.c, evt_yield.c,
|   |   |   evt_fiber.c, evt_pt.c, evt_ucontext.c
|   |--- ptc/
|   |   |--- proc.c, proc_mailbox.c, proc_recv.c, proc_link.c,
|   |   |   proc_monitor.c,
|   |   |   chan_oneshot.c, chan_mpsc.c, chan_mpmc.c,
|   |   |   chan_broadcast.c, chan_watch.c,
|   |   |   sync_mutex.c, sync_rwlock.c, sync_sem.c,
|   |   |   sync_notify.c, sync_barrier.c,
|   |   |   sync_rcu.c,
|   |   |   gate.c, abort.c,
|   |   |   future.c, future_combinators.c,
|   |   |   dispatch.c,               <- dispatch()/reply() macro support
|   |   |   log.c, cfg.c
|   |   \--- lock/                     <- (S)13: full lock subsystem
|   |       |--- lr.c                  <- xtc_lrlock_*  (from lrlck)
|   |       |--- lw.c                  <- xtc_lwlock_*  (from lrlck)
|   |       |--- mgr.c                 <- xtc_lock_mgr_* (from libdb + noxu)
|   |       |--- mgr_alloc.c           <- slab caches, pre-allocated reservoirs
|   |       |--- mgr_list.c            <- per-locker holding lists
|   |       |--- mgr_method.c          <- pluggable lock methods (mode tables)
|   |       |--- conflict.h            <- the 9x9 matrix
|   |       |--- dd.c                  <- deadlock detector (incremental + periodic)
|   |       |--- dd_policy.c           <- victim selection policies
|   |       |--- timer.c               <- lock-wait timeouts
|   |       |--- failchk.c             <- dead-locker GC after a crash
|   |       |--- stat.c                <- per-locker / per-shard counters
|   |       \--- vec.c                 <- atomic-batch "lock vector"
|   |--- orc/
|   |   |--- supervisor.c, svr.c, fsm.c, app.c, reg.c
|   \--- (no PG-specific layer: xtc is a general-purpose runtime)
|       |--- pg_aio.c                  <- subsumes src/backend/storage/aio
|       |--- pg_latch.c
|       |--- pg_palloc.c
|       |--- pg_signal.c
|       \--- pg_backend.c
|--- test/
|   |--- munit.c, munit.h
|   |--- common.c, common.h
|   |--- test_os.c, test_io.c, test_evt.c, test_ptc.c, test_orc.c
|   |--- hegel/
|   |   |--- pbt_deque.c, pbt_mpsc.c, pbt_timer.c,
|   |   |   pbt_supervisor.c, pbt_recv.c, pbt_alloc_ownership.c,
|   |   |   pbt_rcu.c, pbt_lrlock.c, pbt_cfg.c
|   |--- soak/
|   |   |--- soak_chan.c, soak_loop.c
|   \--- ex/
|       |--- ex_async_await.c          <- the (S)12 example
|       |--- ex_pingpong.c
|       \--- ex_supervisor.c
\--- docs/
    |--- architecture.md
    |--- porting.md
    |--- pg-integration.md
    |--- async-await.md                <- deep-dive on (S)12
    \--- platforms.md                  <- per-platform notes
```

### 6.2 Autoconf (BDB/DBSQL style)

```
cd build_unix
../dist/configure --prefix=/opt/xtc \
      --enable-io-uring --enable-numa \
      --with-postgres --with-libumem
make && make check && make soak
```

Out-of-source enforced.  `make analyze` runs cppcheck/clang-analyzer/
splint.  `make coverage` runs lcov.

### 6.3 Meson / Ninja

```
meson setup build_meson \
      -Dbuildtype=debugoptimized \
      -Dio_uring=enabled -Dnuma=auto \
      -Dpostgres=enabled -Dlibumem=enabled
meson compile -C build_meson
meson test    -C build_meson
```

Same options surface as configure; `dist/srcfiles.in` is the
single source of truth, both build files are regenerated from it
by `dist/s_*` scripts.  CI runs both for every PR.

### 6.4  `dist/s_async` -- prototype generation for `xtc_async()`

(Answers your "could we have a tool that finds calls to `xtc_async()`
and creates function prototypes" idea.  Yes -- and it pays off in
two more places besides type-checking.)

**Problem.**  In Strategy C of (S)12 (the always-portable explicit-thunk
form) we want:

```c
t = xtc_async(bar, ARGS(int, a));
c = xtc_await_int(t);
```

But `xtc_async` is variadic -- the compiler can't tell that `bar`
actually takes `int` and returns `int`, so passing the wrong types
in `ARGS(...)` blows up at runtime, not at compile time.

**Solution.**  A dist tool, run as part of `s_all`, that:

1. Greps the source tree for occurrences of `xtc_async(IDENT, ...)`
   and `XTC_ASYNC_DECL(IDENT, ...)`.
2. For each `IDENT`, parses its prototype from a `PUBLIC:` /
   `XTC_ASYNC:` marker comment in the same translation unit (the
   same regex pattern DBSQL's `s_include` already uses).
3. Emits `src/inc/xtc_async_decls.h` containing one strongly-typed
   wrapper macro per discovered async target:

   ```c
   /* generated from: int bar(int);  // XTC_ASYNC: */
   #define XTC_ASYNC_PROTO_bar(ARG_a)                                  \
       _Static_assert(__builtin_types_compatible_p(                    \
           __typeof__(ARG_a), int), "xtc_async(bar): arg 1 must be int"); \
       extern int bar(int);

   /* a typed wrapper that the compiler can fully check */
   static inline xtc_task_t *__xtc_async_call_bar(int a) {             \
       struct __args { int a; } __a__ = { .a = a };                     \
       return __xtc_async_spawn(__xtc_thunk_bar, &__a__,                \
                                sizeof __a__, sizeof(int));            \
   }
   ```

4. Rewrites `xtc_async(bar, ARGS(int, a))` (via a `#define
   xtc_async(F, ...) __xtc_async_call_##F(__VA_ARGS__)`) so the
   compiler sees a real call to `__xtc_async_call_bar(a)` -- type
   errors surface at compile time, including wrong arity.

**Side benefits.**  The same scan emits:

- A registry `xtc_async_registry.c` with `(name, fn, arg_size,
  ret_size)` so `xtc_async_by_name("bar", ...)` can dispatch by
  string for tracing/RPC scenarios.
- `xtc_async_decls.gv` -- a callgraph in graphviz of who calls what
  asynchronously, useful for documentation and dependency review.
- A duplicate-detection pass: if two TUs declare different
  prototypes for the same name we fail the build.

**Same trick for `xtc_cfg`.**  `dist/s_cfg` scans for `xtc_cfg_get_*`
/ `xtc_cfg_set_*` calls, emits a registered-ID table
(`xtc_cfg_ids.h`) so each call site uses an integer ID instead of
a string lookup at runtime, and verifies that all GUC names
referenced anywhere in the tree are declared in `dist/cfg.in`.
This matches the PG GUC-API requirement: types and names checked
at build time, not at startup or first use.

The parsing in both tools is the same kind of half-AST regex
pass DBSQL's existing `s_include` and `gen_inc.awk` use.  No
C parser dependency -- just bash + awk + a tiny `dist/cscan.awk`.

---

## 7. Testing strategy

### 7.1 Unit (munit)

One `test_<layer>.c` per layer.  Same `__diag` /
`munit_assert_*` style as sparsemap/skiplist.  Vendor `munit.{c,h}`.

### 7.2 Property-based (hegel-c)

Per-primitive PBTs under `test/hegel/`:

- **MPSC**: send-order preserved; no message lost; for N producers
  and M each, receiver sees NxM.
- **Mailbox**: selective receive preserves skipped-message order;
  saved messages delivered in original arrival order when match
  predicate becomes true.
- **Work-stealing deque (ST3)**: 1-owner-K-thieves invariant:
  multiset returned == multiset pushed; no double-take; no loss.
- **Timer wheel**: a timer set for `t_now + d` never fires before
  `t_now + d`; cancellation observable.
- **Supervisor**: <= N restarts per W seconds -> supervisor exits.
- **Future combinators**: `when_all`/`when_any`/timeout semantics.
- **Allocator ownership**: every allocation freed by exactly its
  owner (or transferred); no double-free; no leak across
  `xtc_alloc_ctx_delete`.

### 7.3 Soak / stress

`make soak` -- long-running workloads under
ASan/UBSan/TSan/Valgrind/Helgrind.  Required green for tags.

### 7.4 Cross-runtime conformance

Echo / ping-pong / supervisor tests also implemented against
vanilla Tokio (Rust) and Erlang to keep semantics honest.

### 7.5 Buildfarm matrix

Per PR: Linux x86-64 glibc, Linux aarch64 musl, FreeBSD amd64,
Windows MSVC, macOS arm64 (gating).  Nightly: full PG-buildfarm
mirror (illumos, AIX, Windows MinGW, Linux ppc64le, NetBSD,
OpenBSD, DragonFlyBSD).

**What a RELEASE actually qualifies on, and what it does not
(STATUS 2026-09).**  The matrix above is the intended shape; the
honest per-release statement is narrower, and stating it precisely
matters more than stating it broadly:

- A TAG DOES NOT TRIGGER THE NIGHTLY TIERS.  `ci.yml`'s push filter is
  `branches: [main]`, and the 100k-seed swarm and CBMC jobs gate on
  `schedule`/`workflow_dispatch`, so a tag arrives as a `push` and those
  jobs SKIP -- and a skipped job does not fail.  As of 1.49.2 the
  release workflow gates publication on the full CI matrix for the
  tagged commit (`workflow_call`) plus a tag/version check and a
  build-the-tarball-as-a-packager step, but the nightly tiers are still
  not in that path.  RUN THE 100k SWARM BY HAND AT RELEASE TIME.  Doing
  exactly that at 1.49.2 found 3 failing seeds on a freshly-armed oracle
  that no other tier would have surfaced before publication.
- The DST suite needs its OWN build (`--with-io-backend=sim`) and is
  therefore INVISIBLE to `make check`.  A sim-only regression can hide
  behind a fully green native run -- 1.49.2 shipped and then caught
  exactly that (a cyclic slab free list that hung `xtc_slab_destroy`,
  found by `test_sim_lockmgr`).  Run `make check-dst` for every release,
  not just `make check`.
- Sanitizer coverage is per-tier, not universal: ASan/UBSan run the
  NATIVE suite, and the DST harness compiles its own test objects
  without sanitizer flags, so "ASan clean" and "DST clean" are separate
  claims. A sanitized-DST job exists as of 1.49.2 but on a chosen
  SUBSET, because at least one sim test exceeds a practical UBSan time
  budget.
- 1.49.2 qualified locally on: `make check` on io_uring, epoll, poll AND
  select (107 suites each, 0 failures); UBSan and ASan clean; TSan clean
  over the 7-test fiber set; `make check-dst` (67 tests); and a 100k-seed
  4-shard swarm.  The poll/select runs are deliberate, not padding: those
  two backends keep a USERSPACE fd registry like kqueue does, so they are
  the closest available proxy for the kqueue-specific hazards in the
  cancellation/fd-cleanup paths when no BSD host is reachable.
- NOT run for 1.49.2, and therefore NOT claimed: FreeBSD/kqueue,
  illumos/event-ports, Windows/IOCP.  This is the gap that matters most
  for anything touching fd-registration cleanup, which is precisely
  where the historical kqueue multi-registration bug lived.

---

## 8. Naming and style

- Files: `<layer>_<topic>.c`, lowercase snake_case.
- Public API: `xtc_<noun>_<verb>` -- e.g. `xtc_chan_send`,
  `xtc_proc_spawn`, `xtc_future_await`.
- Internal cross-file: `__xtc_<topic>_<verb>` (double underscore).
- OS layer: `__os_*`, never `xtc_os_*`.
- Types: `xtc_<noun>_t` for opaque handles, `struct xtc_<noun>` for
  the actual struct (definition in internal headers only).
- Errors: `XTC_E_*`.
- Macros: `XTC_<TOPIC>_<NAME>`.
- Lowercase-keyword macros (the new exceptions): `dispatch`,
  `reply`, `async`, `await` -- these are the user-facing
  ergonomics; everything else stays `XTC_*`.
- `PUBLIC:` markers parsed by `dist/s_include`, exactly like DBSQL.
- C11.  No GNU extensions in headers; in `.c` files extensions
  are guarded.
- Indentation: 8-column tabs, BDB style.

---

## 9. Milestones (revised)

> STATUS (2026-08): M0 through M17 are ALL COMPLETE and shipped -- the
> library is at v1.35.0, feature-complete for its purpose, with the full
> claim-driven test suite (munit + hegel PBT + deterministic simulation
> + CBMC model-checking) and broad per-commit CI (gcc/clang, ASan,
> UBSan, valgrind, tsan-fibers, musl, macos, freebsd, riscv64,
> windows-msvc, all TLS backends, sim-dst).  M15's Solaris/illumos +
> select halves shipped; the AIX half was retired (see (S)3.1 -- AIX is
> off the roadmap).  This table is retained as the historical build
> order, not an open to-do list; newer work (crypto, prob, futures,
> resource scope + cancellation masking, async causal trace, dispatcher,
> Glommio-inspired proportional-share scheduling + stall watchdog, the
> NUMA buffer-pool research in examples/06_sqlxtc) is tracked in the
> release history and (S)19.

| # | Milestone | Deliverable |
|---|---|---|
| **M0** | Repo skeleton | `dist/`, `src/inc/`, both build systems wired, `make check` runs zero tests successfully on Linux + macOS + Windows. |
| **M1** | L0 `os/` | All `__os_*` groups including `os_globals.c`; munit + hegel for `os_atomic`. |
| **M2** | L1 minimal | `io_poll` + `io_epoll` backends; cross-thread wakeup. |
| **M3** | L2 single-loop | Single-thread event loop, run queue, timer wheel, `xtc_task_spawn` of state-machine tasks. |
| **M4** | L2 coroutines | `evt_pt` (Duff's-device) + `evt_fiber` (asm) + `async()`/`await()` macros ((S)12) + `xtc_yield()` + `XTC_COOP_REGION`. |
| **M5** | L2 multi-loop | ST3 work-stealing deque, executor with N loops, cross-loop wake.  PBT for deque. |
| **M6** | L1 io_uring + kqueue + iocp | All major I/O backends. |
| **M7** | L3 channels + futures | All channel types; future/promise + combinators. |
| **M8** | L3 processes + mailboxes | `xtc_proc_*`, selective receive, links, monitors, `xtc_exit`.  PBT. |
| **M9** | L3 sync + dispatch | All sync primitives; `dispatch()`/`reply()` sugar. |
| **M10** | L4 orc | Supervisor (4 strategies), `xtc_svr`, `xtc_fsm`, `xtc_app`, `xtc_reg`.  PBT. |
| **M11** | Memory model | `xtc_alloc_ctx`, slab caches, ownership transfer, libumem-debug flags. |
| **M12** | Shared globals | `XTC_GLOBAL`/`XTC_PERLOOP`/`XTC_FN_STATIC`/`XTC_TLS` macros + `dist/s_globals` + `dist/s_signals` lints. |
| **M13a** | RCU primitive | `xtc_rcu` epoch-based reclamation; PBT for read-side wait-freedom; basic benchmarks. |
| **M13b** | LRLock + LWLock | `xtc_lrlock` (a C left-right lock -- technique of Jon Gjengset, github.com/jonhoo/left-right) + `xtc_lwlock`; PBT (lin-checker); micro/macro benchmarks vs `xtc_rwlock`. |
| **M13c** | Lock manager | Port from `~/ws/libdb` + `~/ws/noxu`; 9-mode matrix, intent locks, promotion, sharded tables, incremental + periodic deadlock detector with all victim policies, resource caps from (S)13.5; full (S)13.8 test/bench/scale/exhaust suite. |
| **M14** | `xtc_cfg` + `xtc_log` + `dist/s_async` + `dist/s_cfg` | Function-call config API, per-loop logging, prototype-generation tools. |
| **M15** | L1 Solaris + AIX + select | Tier-2 platform completeness. |
| **M17** | Conformance + benchmarks | Cross-runtime conformance vs Tokio + Erlang; published p99 numbers. |

---

## 10. Open design questions (revised)

These remain for your sign-off.  Defaults given are my recommendation.

| # | Question | Default |
|---|---|---|
| Q1 | Stackless or stackful coroutines? | **Both**: stackful (fiber asm) is the default; protothreads automatic on platforms without fiber asm; ucontext bridge in between. |
| Q2 | How shared-nothing? | **Soft Seastar**: per-loop default; cross-loop access only via channels/mailboxes/shared-buffer handles. |
| Q3 | Mailbox = MPSC or BEAM-with-save-queue? | **BEAM with save queue.**  Bounded variant available via channels. |
| Q4 | Cancellation propagation | **`xtc_abort_source` (cooperative) + `xtc_exit` (kill).** No implicit structured concurrency. |
| Q5 | Allocator | **Pluggable + per-task arena + slab caches + ownership domains** (libumem-shaped). |
| Q6 | OTP scope | Yes: supervisor, svr, fsm, app, reg.  No (for now): distribution, hot reload, ETS. |
| Q7 | Multi-process from L0 | **L0 has the primitives, L1-L4 don't use them in v1.** Cross-fork spawn/link/monitor (xtc_xproc) is the one opt-in multi-process consumer. |
| Q8 | License | **ISC license.** |
| Q9 (new) | Configure-time vs runtime backend selection | **Configure-time only.** No vtable on hot path. |
| Q10 (new) | Default loop count | **`__os_ncpus()`**, configurable down to 1 for the strict-degraded build. |
| Q11 (new) | Coroutine stack size default | **64 KiB with guard page**, configurable per-spawn. |
| Q12 (new) | Default scheduling discipline | **Preemptive at await/yield boundaries**, with `XTC_COOP_REGION` for strict cooperative blocks.  `xtc_yield()` available as the explicit reduction-trip. |
| Q13 (new) | Where do RCU/LRLock/LWLock live | **L3 (`ptc/sync_rcu.c` for RCU; `ptc/lock/` for the lock subsystem)**.  Each can be disabled at configure time on platforms with quirky atomics. |
| Q14 (new) | `xtc_cfg` source-precedence semantics | **Match PG GUC** (`SOURCE_DEFAULT < FILE < SESSION < OVERRIDE`), so the migration is mechanical. |
| Q15 (new) | Default deadlock detector | **`XTC_DD_INCREMENTAL`** for everyday workloads; **`XTC_DD_HYBRID`** recommended after M13c benchmarking; periodic-only for legacy parity. |
| Q16 (new) | Default victim policy | **`XTC_DD_OLDEST`** (PG/Oracle convention).  `XTC_DD_SMALLCOST` recommended once user code starts setting per-locker abort costs. |

---

## 11. Risks (revised)

1. **Platform matrix is huge.**  AIX + illumos + Windows MinGW are
   labour-intensive.  Mitigation: tier the matrix; only Tier 1
   gates PRs.
2. **io_uring kernel-version sensitivity.**  Mitigation: probe at
   configure, fall through to epoll cleanly.
3. **Fiber asm per arch.**  Boost.context already has them; we
   reimplement under our license, but it's still 12 small `.S`
   files to maintain.  Mitigation: write a CI test that does
   `make_fcontext`/`jump_fcontext` round-trip on every arch.
4. **MSVC + C11 atomics edge cases.**  Mitigation: `__os_atomic`
   shim hides the compiler.
5. **Selective receive O(N^2) trap.**  BEAM's save-queue + scan-mark
   trick; implement on day 1.
6. **Two build systems drifting.**  `dist/srcfiles.in` is the SoT;
   CI runs both.
7. **Staying useful standalone.**  xtc must be useful on its own
   for greenfield C servers, not tied to any single downstream
   consumer.  Mitigation: every layer L0-L4 is general-purpose,
   tested and shipped independently of any adapter.
8. **Predictable p99 is hard.**  Even one slow path (e.g. an
   accidental kernel call in the steady-state) wrecks tail
   latency.  Mitigation: latency-histogram tests in `make soak`
   that fail the build if p99 regresses.
9. **LRLock under threaded mode may behave differently than under
   processes.**  The 8-core data was inconclusive; threaded mode
   amplifies cache-line bouncing because there's no kernel
   boundary.  Mitigation: re-benchmark `xtc_lrlock` and
   `xtc_lwlock` specifically under simulated threaded-PG
   contention in M13c *before* promoting them as the recommended
   primitive for ProcArray-style use cases.

---

## 12.  `async()` / `await()` in C -- yes, with caveats

The user asked: can we get to this?

```c
int bar(int a)
{
    return a ^ 2;
}

int foo(int a, char *b)
{
    int c;
    xtc_task_t *t;

    t = async(bar(a));     /* spawn, do not wait */
    /* ... do something else ... */
    c = await(t);          /* cooperatively wait, return value */

    return c;
}
```

**Short answer: yes, with three implementation strategies, two of
which give us *exactly* this syntax and one of which requires a
small syntactic compromise on portability-only platforms.**

The challenge is that `async(bar(a))` looks like a function call
on `bar(a)`, but we want to *defer* `bar(a)` and return a task
handle.  In C without compiler help, you cannot pass an
"unevaluated expression" as an argument.  We need either:

- a macro that captures `bar` and `a` separately (lose the
  literal syntax but stay portable), **or**
- a compiler extension that supports nested functions / blocks /
  statement expressions (keep the literal syntax on most
  compilers), **or**
- a stackful fiber that runs `bar(a)` to completion in a separate
  context (keep the literal syntax everywhere, at the cost of a
  fiber switch).

We will offer **all three**, selected at configure time and
documented as such.

### 12.1 Strategy A -- fiber-based (default, fully portable to the literal syntax)

`async(EXPR)` is a macro that:

1. Allocates a small fiber stack from the per-loop slab (`xtc_cache`).
2. Captures `EXPR` as an *expression to evaluate inside the fiber*
   by emitting a one-shot trampoline function that closes over
   the calling frame via a stack copy.
3. Returns a `xtc_task_t *` whose result slot is the fiber's
   return value.

```c
/*
 * Sketch of src/inc/xtc_async.h
 *
 * Requires: stackful fiber substrate (evt_fiber.c) -- available on
 * every arch we ship asm for, plus the ucontext fallback.  Works
 * with gcc, clang, MSVC.
 */

#define async(EXPR) \
    __xtc_async_capture(__FILE__, __LINE__, \
        __XTC_ASYNC_TRAMPOLINE_BEGIN \
            __typeof__(EXPR) __xtc_result__ = (EXPR); \
            __xtc_fiber_return(&__xtc_result__, sizeof __xtc_result__); \
        __XTC_ASYNC_TRAMPOLINE_END)

#define await(T) \
    ({ \
        __typeof__(*(T)->__result_hint__) __xtc_out__; \
        (void)__xtc_task_await((T), &__xtc_out__, sizeof __xtc_out__); \
        __xtc_out__; \
    })
```

The trick is `__XTC_ASYNC_TRAMPOLINE_*`: on GCC/Clang this expands
to a statement expression `({ ... })` that creates the trampoline
inline.  On MSVC (which lacks statement expressions and nested
functions both), it expands to a numbered top-of-translation-unit
trampoline declaration plus a call site that invokes
`__xtc_fiber_spawn` with a captured-arg blob.

For a function call like `bar(a)` the trampoline is:

```c
/* what async(bar(a)) expands to, fiber-mode, GCC/Clang */
xtc_task_t *t = ({
    /* capture the lexical environment by value */
    struct __xtc_env__ { int a; } __env__ = { .a = a };
    /* trampoline runs in the new fiber */
    static int __xtc_trampoline__(void *_env, void **out_result) {
        struct __xtc_env__ *e = _env;
        int r = bar(e->a);
        *out_result = (void*)(intptr_t)r;
        return 0;
    }
    __xtc_async_spawn(__xtc_trampoline__, &__env__, sizeof __env__,
                      sizeof(int));
});
```

`await(t)` then performs `xtc_future_await` (cooperative; if `foo`
itself is running on a fiber, this just parks the fiber until
the inner one completes).

**Caveats and what this buys:**

- Works for any C expression `EXPR`, not just function calls:
  `async(a*b + c[d])`, `async(big_compute(p, q, &out))`, etc.
- Local-variable capture is by value, copied at the moment of
  `async()` -- exactly what a Rust `move ||` closure does.  No
  surprise mutation.
- Cost: one fiber stack (cached/recycled), one heap copy of the
  captured frame (typically 0-64 bytes), one fiber switch on
  await.  Fiber switches are ~30 ns on modern x86-64 with our
  ASM; significantly cheaper than a syscall.
- The enclosing function `foo()` itself does NOT need to be
  declared specially -- `await()` works because `foo` is *also*
  running on a fiber (every xtc task is).  This is the key
  property that makes the syntax look like Tokio: there is no
  `async fn foo` keyword; **every entry point into xtc is
  automatically on a fiber.**
- On compilers without nested functions (clang, MSVC) the
  trampoline is hoisted to file scope and a per-call-site
  numbered name is used (`__xtc_tramp_<file>_<line>`).  We
  generate these via a `dist/s_async` preprocessing step or via
  a smaller variant of the macro that requires the user to write:

  ```c
  /* clang/MSVC fallback if -DXTC_NO_NESTED_FN */
  XTC_ASYNC_FN(int, my_bar_call, (int a)) { return bar(a); }
  /* ... */
  t = async_call(my_bar_call, a);    /* slight syntax compromise */
  ```

  We hide this behind one macro: `async_e(EXPR)` is the GCC-only
  literal form; `async(F, ...)` is the portable form; both
  return `xtc_task_t *`.

### 12.2 Strategy B -- protothread-based (graceful-degradation mode)

When the build has only Duff's-device coroutines (no fiber asm,
no ucontext -- embedded, or constrained illumos/AIX), `async()`
and `await()` still work, but with the protothread tax: locals
in the *enclosing* function must be in a state struct, and the
function must be wrapped:

```c
XTC_TASK(int, foo, (int a, char *b))   /* wraps as a protothread */
{
    XTC_LOCALS(int c; xtc_task_t *t;)  /* lift locals into pt frame */
    XTC_BEGIN();

    XTC_LOCAL(t) = async(bar, a);
    /* ... do something else (no syscalls -- must be cooperative) ... */
    XTC_LOCAL(c) = await_int(XTC_LOCAL(t));

    XTC_RETURN(XTC_LOCAL(c));
    XTC_END();
}
```

Same logical behaviour, uglier syntax.  This is the floor of
graceful degradation -- the *literal* `async(bar(a))` syntax is
not achievable here without a fiber, because Duff's device
cannot resume across a yield without lifting locals.

### 12.3 Strategy C -- explicit thunk (always portable, always cheap)

This is a forever-fallback for programmers who can't or don't
want fibers and don't want the protothread macros either:

```c
int foo(int a, char *b)
{
    int c;
    xtc_task_t *t;

    /* portable everywhere; cheapest possible spawn */
    t = xtc_async(bar, ARGS(int, a));
    /* ... do something else ... */
    c = xtc_await_int(t);
    return c;
}
```

Here `xtc_async()` is a variadic macro that builds the args
struct from `ARGS(type, val, ...)` and finds (or generates via
`XTC_ASYNC_DECL(bar, int, (int))`) a thunk with a known
signature.  Zero magic.  Slightly more typing.  Always works.

### 12.4 Recommendation

- The **default** build on every Tier 1 platform supports
  `async(bar(a))` literally -- fiber-based, GCC/Clang/MSVC.
- The **constrained** build (no fiber asm, no ucontext) requires
  the protothread `XTC_TASK` macros or the explicit-thunk form.
- Our *examples and docs* always show the literal-syntax form
  first, with a `#ifdef XTC_HAVE_FIBER` note pointing at the
  fallbacks.

So the answer to "could this work in C with our new code?" is
**yes**, with the literal syntax on every platform that has fiber
asm or ucontext (which is every Tier 1 platform), and a
documented graceful-degradation path for the rest.

A worked example will live at `test/ex/ex_async_await.c` and run
in CI, exactly as the user wrote it.

---

## 13. Lock manager (`ptc/lock/`)

This is large enough to deserve its own section.  We are pulling in
working implementations from three places, renaming to xtc style,
and adding the missing pieces (lock modes / intent locks / promotion /
deadlock detection / resolution / resource caps) that none of the
three have all of.

### 13.1 Sources

| Code we pull in | From | Becomes |
|---|---|---|
| LRLock implementation (`lrlock.c`/`lrlock.h`, ~1.2k LoC) | `~/ws/postgres/lrlck/src/{backend/storage/lmgr,include/storage}/lrlock.{c,h}` | `src/ptc/lock/lr.c` + `src/inc/lock_lr.h` -- `xtc_lrlock_*` |
| LWLock implementation (`lwlock.c`/`lwlock.h`/`lwlocklist.h`, ~2.1k LoC) | `~/ws/postgres/lrlck/src/{backend/storage/lmgr,include/storage}/lwlock*.{c,h}` | `src/ptc/lock/lw.c` + `src/inc/lock_lw.h` -- `xtc_lwlock_*` |
| Lock-mode + intent-lock matrix (NG/READ/WRITE/IREAD/IWRITE/IWR/READ_UNCOMMITTED/WWRITE, conflict matrix, lockers, lock-list management) | `~/ws/libdb/src/lock/{lock,lock_alloc,lock_id,lock_list,lock_method,lock_region,lock_util}.c` (~5k LoC) | `src/ptc/lock/mgr.c` + `src/inc/lock_mgr.h` -- `xtc_lock_mgr_*` |
| Deadlock detection: build waits-for graph, find cycle, victim policies (DEFAULT/EXPIRE/MAXLOCKS/MAXWRITE/MINLOCKS/MINWRITE/OLDEST/RANDOM/YOUNGEST), abort + rollback signal | `~/ws/libdb/src/lock/lock_deadlock.c` (~1k LoC) | `src/ptc/lock/dd.c` -- `xtc_lock_dd_*` |
| Lock timer / expiry / fail-check | `~/ws/libdb/src/lock/{lock_timer,lock_failchk}.c` | `src/ptc/lock/timer.c`, `src/ptc/lock/failchk.c` |
| Sharded lock tables, **incremental** waits-for graph (O(1) cycle check on the wait path), thread-locker share groups, configurable `lock_timeout_ms`, statistics | `~/ws/noxu/crates/noxu-txn/src/{lock_manager,deadlock_detector,lock_info}.rs` (~2k LoC, Rust -> ported to C) | merged into `src/ptc/lock/mgr.c` and `src/ptc/lock/dd.c` |

Nothing is copy-pasted as-is.  Each source is **rewritten to xtc
conventions** (`__xtc_*` / `xtc_*` naming, `int` returns with
out-params, `XTC_E_*` errors, `__os_*` for syscalls, BDB-style
file/function comment block, `PUBLIC:` markers parsed by
`dist/s_include`).  The algorithms are unchanged -- we are buying
the correctness work, not the prose.  Each port carries the
upstream copyright notice in the file header.

### 13.2 Layered API

```
+------------------------------------------------------------------+
| Lock manager (`xtc_lock_mgr`):                                      |
|   - sharded hash table of lock objects (key -> lock)                |
|   - lockers (xtc_locker_t = an xtc_proc + transaction ID)          |
|   - 9-mode conflict matrix (BDB)                                   |
|   - intent locks + promotion                                       |
|   - per-locker timeouts                                            |
|   - deadlock detector callbacks                                    |
|   - resource caps ((S)13.5)                                          |
|-------------------------------------------------------------------|
| Deadlock detector (`xtc_lock_dd`):                                  |
|   - incremental waits-for graph maintained on the wait path        |
|   - on-demand cycle scan with multiple victim policies             |
|   - victim notification via xtc_send (kill envelope)               |
|-------------------------------------------------------------------|
| Latches: low-level cooperative locks the lock manager itself uses  |
|   - `xtc_mutex` (parking)        - `xtc_rwlock` (parking, fair)    |
|   - `xtc_lwlock` (LWLock-shape)  - `xtc_lrlock` (left-right)       |
|   - `xtc_spinlock` (debug-only; bare CPU spin under TSan)          |
|-------------------------------------------------------------------|
| Atomic primitives (`__os_atomic_*`): C11 atomics + futex/Wait      |
\-------------------------------------------------------------------+
```

The sync primitives (`sync_mutex.c` etc.) stay above the lock
manager: they are the *latches* the manager itself uses to
protect its shards.  They are themselves implemented with
`__os_atomic_*` directly, never with the lock manager (that
would be a circular dependency).

### 13.3 Lock modes and conflict matrix (BDB)

We adopt BDB's nine-mode lattice verbatim because it is the most
complete lock matrix in the open-source database tradition.

| Mode | xtc constant | Meaning |
|---|---|---|
| 0 | `XTC_LOCK_NG` | Not granted (sentinel) |
| 1 | `XTC_LOCK_R` | Shared / read |
| 2 | `XTC_LOCK_W` | Exclusive / write |
| 3 | `XTC_LOCK_WAIT` | Wait-for-event placeholder |
| 4 | `XTC_LOCK_IW` | Intent exclusive / intent-write |
| 5 | `XTC_LOCK_IR` | Intent shared / intent-read |
| 6 | `XTC_LOCK_IWR` | Intent read+write |
| 7 | `XTC_LOCK_RU` | Read-uncommitted (degree-1 isolation) |
| 8 | `XTC_LOCK_WW` | Was-written (degraded retain) |

The conflict matrix is a 9x9 byte table compiled into
`src/ptc/lock/conflict.h`, with a unit test that verifies the
IW/IR/IWR rows against the canonical Gray/Lorie/Putzolu/Traiger
paper.

### 13.4 Lock promotion

A locker that holds a weaker mode (e.g. `XTC_LOCK_R`) and requests
a stronger mode (`XTC_LOCK_W`) on the same object goes through a
*promotion path*:

1. The request is enqueued **ahead** of any other waiters not
   already holding a lock on this object (avoids the convoy
   starvation problem).
2. If the upgrade conflicts with another current holder, the
   detector immediately checks for a deadlock cycle that
   includes this new edge.  Promotion is a frequent source of
   deadlocks that does not show up in vanilla wait-for graphs
   unless the detector explicitly models the locker's existing
   holdings.
3. If a cycle is found, the upgrade caller is the natural
   victim (smallest "abort cost" -- it is already holding a
   lock so its abort is cheap to roll back).
4. Upgrade requests do not deadlock-with-self: a locker can
   upgrade its own lock without going through the detector.

The promotion ladder is fixed: `R` -> `IW`/`IWR` -> `W`.  Other
transitions return `XTC_E_LOCK_BAD_PROMOTE`.

### 13.5 Resource governance

Three exhaustion vectors get explicit caps and reservoirs.
Nothing in the lock manager allocates from the heap on the
wait path -- every datum is pre-allocated at
`xtc_lock_mgr_init` time.

| Resource | Cap knob | Mechanism | What happens at the cap |
|---|---|---|---|
| Lock objects | `max_locks` | Slab cache pre-allocated; per-shard reservoir | `XTC_E_LOCK_NOMEM`; detector picks a victim |
| Locker descriptors | `max_lockers` | Slab cache | Same |
| Lock-list cells per locker | `max_objects` | Slab cache | Same |
| Waiter notify pairs | `max_waiters` | Pool, recycled | Same |
| Wait queue depth per object | `max_wait_depth` | Bounded queue with backpressure | New waiters return `XTC_E_LOCK_TOOBUSY` immediately; lock manager has *not* gone into the wait state |
| Stack per `xtc_proc` fiber | `proc_stack_size` (64 KiB) + guard page | Guard-page fault -> `sigaltstack` handler | Supervisor restarts the offending proc, no others affected |
| CPU per task | `task_reductions` | Reduction counter; preempts at await/yield | Task moves to back of run queue (BEAM model) |
| Memory per `xtc_proc` | `proc_alloc_cap` | Per-proc arena ceiling | `xtc_palloc` returns `XTC_E_NOMEM`; trips `XTC_CHECK_CANCEL()` |
| Memory per executor | `executor_alloc_cap` | Sum-of-procs ceiling | Spawns return `XTC_E_RESOURCE`; supervisor backpressure |
| Open file descriptors | `max_fds` | Counted at `__os_open`/`__os_socket` | `XTC_E_NFILE`; reaper task tries idle fds first |
| io_uring SQEs in flight | `uring_depth` | Bounded SQ ring | Submitter parks via `xtc_notify` |
| Wakers in flight (cross-loop) | `inbox_depth` | Bounded MPSC | Configurable: park / drop / error |

Every cap is exposed as an `xtc_cfg` knob with a default,
min, max, and a hot-reload behaviour: caps that *grow* take
effect immediately by enlarging slab caches; caps that
*shrink* log a warning and take effect on next executor restart.

### 13.6 Deadlock detection and resolution

We implement *both* the BDB on-demand detector and the Noxu
incremental detector and let configuration pick which is
active.  They are not redundant -- they have different cost
profiles:

- **Incremental (`XTC_DD_INCREMENTAL`, default).**  When a
  locker enters the wait path, an edge `(waiter -> owner)`
  is added to a process-wide `xtc_lock_dd_graph` (a small
  `xtc_lrlock`-protected map).  Before sleeping, the
  detector performs a depth-first cycle search starting
  at the new waiter; if a cycle exists it includes the new
  edge.  Cost is O(cycle length) on the wait path; zero
  cost on the no-wait fast path.  Noxu's algorithm.
- **Periodic (`XTC_DD_PERIODIC`).**  A dedicated detector
  `xtc_proc` wakes every `dd_interval_ms` (default 250 ms)
  and rebuilds the full waits-for graph by scanning all
  shards.  More expensive but catches subtle cycles missed
  by the incremental detector when wakeups race with new
  waits.  BDB's algorithm.  We always run periodic on a
  slow timer (`dd_periodic_full_ms`, default 30 s) even when
  incremental is the primary, as a safety net.
- **Hybrid (`XTC_DD_HYBRID`, recommended after M13
  benchmarking).**  Incremental on every wait, full periodic
  every 30 s, and a *triggered* full scan when any locker
  has been blocked for more than `dd_suspicious_ms`
  (default 1 s).

When a cycle is detected the detector runs a **victim
selection policy**.  Full BDB menu plus two new ones:

| Policy | xtc constant | Selects |
|---|---|---|
| Default | `XTC_DD_DEFAULT` | Same as `OLDEST` |
| Expire | `XTC_DD_EXPIRE` | Anyone whose lock has expired |
| Max-locks | `XTC_DD_MAXLOCKS` | Locker holding most locks |
| Max-write | `XTC_DD_MAXWRITE` | Locker holding most write locks |
| Min-locks | `XTC_DD_MINLOCKS` | Locker holding fewest locks (cheapest rollback) |
| Min-write | `XTC_DD_MINWRITE` | Locker holding fewest write locks |
| Oldest | `XTC_DD_OLDEST` | Oldest transaction (highest seniority survives -- PG/Oracle convention) |
| Random | `XTC_DD_RANDOM` | Random victim (good for testing fairness) |
| Youngest | `XTC_DD_YOUNGEST` | Newest transaction (least invested) |
| **Lowest-priority** | `XTC_DD_LOWPRIO` | Locker with smallest `xtc_proc.priority` (xtc-new) |
| **Smallest-cost** | `XTC_DD_SMALLCOST` | Locker reporting smallest abort-cost via `xtc_locker_set_cost()` (xtc-new) |

Resolution path: the chosen victim's `xtc_proc` receives a
special `{'$xtc_dd_abort', cycle, victim}` mailbox message at
the **head** of its mailbox (jumps the queue).  The locker
observes this at its next `await`/`xtc_yield`/`XTC_CHECK_CANCEL()`
and unwinds with `XTC_E_DEADLOCK`.  All locks held by that
locker are released as part of `xtc_proc` cleanup.  No
longjmp-from-inside-the-detector -- the detector only signals;
the victim chooses *when* to die at a known-safe point.

Retry policy is the caller's: most users wrap an entire
transaction in `xtc_txn_run(...)` which catches
`XTC_E_DEADLOCK` and re-runs the closure with exponential
backoff and a retry cap.

### 13.7 Layered API surface (selected)

```c
/* --- LRLock --- */
xtc_lrlock_t *xtc_lrlock_create   (size_t data_size, xtc_lr_apply_fn,
                                   xtc_lr_sync_fn, const char *name);
const void   *xtc_lrlock_read_begin (xtc_lrlock_t *);
void          xtc_lrlock_read_end   (xtc_lrlock_t *);
void         *xtc_lrlock_write_begin(xtc_lrlock_t *);
void          xtc_lrlock_apply_op   (xtc_lrlock_t *, const void *op, size_t);
void          xtc_lrlock_publish    (xtc_lrlock_t *);
void          xtc_lrlock_write_end  (xtc_lrlock_t *);

/* --- LWLock --- */
int  xtc_lwlock_init     (xtc_lwlock_t *, const char *tranche);
int  xtc_lwlock_acquire  (xtc_lwlock_t *, xtc_lw_mode_t);   /* SHARED/EXCL */
int  xtc_lwlock_try      (xtc_lwlock_t *, xtc_lw_mode_t);
void xtc_lwlock_release  (xtc_lwlock_t *);

/* --- Heavyweight lock manager --- */
xtc_lock_mgr_t *xtc_lock_mgr_create(const xtc_lock_cfg_t *);
int  xtc_locker_create (xtc_lock_mgr_t *, xtc_proc_t *owner, xtc_locker_t **);
int  xtc_lock_get      (xtc_locker_t *, const xtc_lock_key_t *,
                        xtc_lock_mode_t, uint32_t flags,
                        xtc_lock_h_t *out);              /* may park */
int  xtc_lock_get_async(xtc_locker_t *, ..., xtc_future_t **out); /* awaitable */
int  xtc_lock_put      (xtc_locker_t *, xtc_lock_h_t);
int  xtc_lock_promote  (xtc_locker_t *, xtc_lock_h_t, xtc_lock_mode_t);
int  xtc_lock_vec      (xtc_locker_t *, const xtc_lock_req_t *, int n);
                       /* atomic batch acquire -- BDB-style "lock vector" */

/* --- Deadlock detector --- */
int  xtc_lock_dd_set_policy(xtc_lock_mgr_t *, xtc_dd_policy_t);
int  xtc_lock_dd_run_now   (xtc_lock_mgr_t *, int *victims_aborted);
int  xtc_lock_dd_get_graph (xtc_lock_mgr_t *, xtc_dd_graph_t *out);
```

`xtc_lock_get_async` is the loop-friendly variant: returns a
`xtc_future_t` so a request can be `await`ed without parking
the fiber on a kernel primitive.  This is the version PG-on-xtc
will use -- it lets thousands of waiters coexist on a few OS
threads.

### 13.8 Testing & benchmarking strategy

*The standalone testing strategy ((S)7) covers basic primitives.
Locks need a more aggressive program because they are the
hottest code in any database.*

#### 13.8.1 Correctness testing

- **Unit (munit).**  Per-mode acquire/release; conflict-matrix
  table-driven test (every cell of the 9x9 matrix verified);
  promotion ladder; intent-lock semantics.
- **Property-based (hegel).**  Per-primitive invariants:
  - `pbt_lr.c`: writers never see a stale read; epoch counter
    monotone; oplog never grows beyond `oplog_capacity`.
  - `pbt_lw.c`: at most one writer; readers see a consistent
    pre/post snapshot; release matches acquire.
  - `pbt_mgr.c`: for any sequence of acquire/release/promote,
    the conflict matrix is honoured at every point.
  - `pbt_dd.c`: every cycle in a randomly-generated waits-for
    graph is detected; no false positives; victim selection
    matches the policy.
  - `pbt_promote.c`: every promotion that should deadlock does;
    every promotion that shouldn't, doesn't.
- **Linearizability harness (vendored, ~300 LoC).**  Lin-checker
  for `xtc_lwlock` and `xtc_lrlock`: enumerates short
  interleavings (3 threads x 6 ops) and verifies a valid
  linearization exists in the conflict matrix.
- **Sanitizers.**  Every test runs under TSan, ASan, UBSan,
  Helgrind, DRD.  TSan-clean is a release-blocker.
- **Loom-style model checker (optional, `--with-loom`).**  Tiny
  C port of Rust's `loom` for the wait-free LRLock read path --
  exhaustive interleaving search up to N=4 threads.  Only way
  to *prove* the wait-free path is correct under all memory
  orderings.
- **Conformance.**  Same bank-account-transfer 2PL stress run
  against xtc, BDB, vanilla pthread, and noxu Rust LM -- all
  four must produce identical commit/abort histograms
  (modulo randomized victim policies).

#### 13.8.2 Macro benchmarks

Under `bench/lock/`, with a `bench_runner` driver that emits CSV
plus latency histograms (HdrHistogram-shaped):

| Bench | What it measures |
|---|---|
| `bm_read_only` | LRLock vs LWLock-shared vs `xtc_rwlock` read scalability, 1...256 threads |
| `bm_write_only` | Single-writer throughput, contention p50/p95/p99/p999 |
| `bm_read_write_mix` | 80/20, 95/5, 99/1 read/write mixes |
| `bm_promotion_storm` | All threads upgrade R->W concurrently |
| `bm_deadlock_storm` | Constructed cycles at increasing rate -- detector latency p99 |
| `bm_proc_array` | The PG ProcArray-snapshot scenario from the LRLock RFC |

Results auto-published to `docs/bench/`.  CI fails the build if
**p99** regresses by more than 5% vs the previous tagged release
on Linux x86-64 glibc.

#### 13.8.3 Micro benchmarks

Under `bench/lock/micro/`, with cycle-count targets:

- `u_acquire_uncontended` -- LRLock read <= 6 ns; LWLock shared <= 12 ns; mgr fast path <= 80 ns.
- `u_cas_pingpong` -- baseline two-thread CAS cost.
- `u_dd_cycle_check` -- incremental detector at graph sizes 8 / 64 / 512 / 4096.  Linear in cycle length.
- `u_promote_cas` -- fastest possible R->W promotion (no contention).

#### 13.8.4 Scalability testing

- **Thread count sweep.**  1, 2, 4, 8, 16, 32, 64, 128, 256
  threads on the largest box we have (community bare-metal
  two bare-metal hosts per the
  `pg-numa-benchmark` skill).  Plot throughput and p99 vs
  thread count for each macro bench.
- **NUMA sweep.**  Same workloads with reactors pinned
  per-NUMA-node and across nodes; cross-node contention
  curves.
- **CPU-budget sweep.**  Under cgroup CPU limits at 50%, 75%,
  100% -- we want graceful degradation, not cliffs.
- **Cache-line behavior.**  `perf c2c` runs as part of CI on
  the contention benches; false-sharing regressions fail
  the build.

#### 13.8.5 Resource-exhaustion testing

Dedicated suite under `test/exhaust/` that *intentionally*
starves each cap in 13.5 to verify the documented behaviour:

| Test | Starves | Expected outcome |
|---|---|---|
| `ex_max_locks` | `max_locks + 1` | `XTC_E_LOCK_NOMEM` and detector picks a victim |
| `ex_wait_depth` | One object's wait queue | `XTC_E_LOCK_TOOBUSY` immediately |
| `ex_proc_alloc` | A proc's arena | `XTC_E_NOMEM`; clean unwind |
| `ex_stack_overflow` | Recurse to guard page | Supervisor restarts the offending proc, no others affected |
| `ex_fd_exhaustion` | `max_fds` | Reaper task recovers idle fds; else `XTC_E_NFILE` |
| `ex_uring_full` | Oversubmit io_uring SQEs | Submitter parks |
| `ex_inbox_full` | Cross-loop MPSC | Configured policy (park / drop / error) |
| `ex_dd_cycle_long` | Construct a 1024-deep cycle | Detector still completes in bounded time; victim selected |

#### 13.8.6 Soak

`make soak-lock` runs the workloads from 13.8.2 for 1 hour each
under TSan and Helgrind.  Required green for any tag.

### 13.9 Where this lands in milestones

The original M13 ("RCU + LRLock + LWLock") splits into three
milestones -- see the revised table in (S)9.

---

## 14. SQL query traversal -- a worked example

The pitch is concrete only when we trace what actually happens.
Below we follow one ordinary OLTP query end-to-end through xtc.
This is an illustrative walkthrough of a database server built on
xtc -- hypothetical, but every step is backed by a primitive
already designed.

### 14.1 The query

```sql
-- Two-table join with an aggregate, ORDER BY, LIMIT.
-- Realistic mid-complexity OLTP shape; I/O on three relations,
-- a syscache hit on a third, and a write of one heap row at commit.
BEGIN;
  SELECT  c.region,
          SUM(o.amount) AS total
  FROM    orders o
  JOIN    customers c ON c.id = o.customer_id
  WHERE   o.created_at > now() - interval '7 days'
          AND c.tier = 'gold'
  GROUP BY c.region
  ORDER BY total DESC
  LIMIT 10;

  UPDATE customers SET last_seen = now()
          WHERE id IN (SELECT customer_id FROM recent_logins);
COMMIT;
```

Assume:

- `orders` is large (TB-scale, partitioned by month, on direct
  io_uring reads).
- `customers` and `recent_logins` are smaller (in shared
  buffers, mostly).
- This is one session out of ~= 8 000 active sessions.
- The xtc executor has 32 reactors pinned to 32 cores.

### 14.2 Connection-level: the session is an `xtc_proc`

The TCP listener is a single `xtc_proc` (call it `listener_pid`)
running on reactor 0, awaiting accept events from `xtc_io`
(io_uring `IORING_OP_ACCEPT`).  When a new connection arrives:

```c
/* simplified pg_backend.c sketch */
xtc_pid_t backend;
xtc_proc_spawn(&backend, pg_backend_main, conn_fd,
               &(xtc_proc_opts_t){
                   .name        = "backend",
                   .mailbox_cap = XTC_MAILBOX_UNBOUNDED,
                   .stack_size  = 128 * 1024,
                   .reactor     = XTC_REACTOR_LEAST_LOADED,
               });
```

The new backend is now *the* session struct: every formerly-global
PG variable for this session lives in `pg_backend_state` (a field
on the `xtc_proc` user data).  No TLS, no `__thread`, no
`MyProcPid`.  `xtc_self()->pid` is the session ID.

### 14.3 BEGIN: just a state transition

The backend reads the `BEGIN` from its socket:

```c
xtc_io_op_t op = { .kind = XTC_IO_RECV, .fd = conn_fd, ... };
int nread = await(xtc_io_submit(&op));   /* fiber parks until io_uring CQE */
```

`await` parks the fiber on its waker; reactor 0 keeps running
other sessions in the meantime.  When the bytes arrive, the
io_uring CQE delivers a tag pointing to this fiber's waker; the
reactor reschedules it.  The backend transitions to `IN_TXN`,
allocates an `xtc_alloc_ctx_t` rooted at the proc:

```c
bk->txn_ctx = xtc_alloc_ctx_new(bk->proc_ctx, "txn");
```

All memory allocated for this transaction lives under `bk->txn_ctx`
and is released atomically on COMMIT or ROLLBACK.

### 14.4 Parse / plan / execute: where the async actually starts

The SELECT is parsed and planned.  Planning is mostly CPU-bound
and in-memory -- no awaits.  When planning needs the syscache (e.g.
to look up `customers` and `orders` metadata), we hit the first
interesting xtc primitive: **`xtc_rcu`**.

```c
/* relcache.c style, on xtc */
const pg_class_t *rel = NULL;
xtc_rcu_read_begin(&relcache);
    rel = relcache_lookup(rel_oid);    /* wait-free read */
    if (rel == NULL) rel = miss;        /* caller will fault in */
xtc_rcu_read_end(&relcache);
```

No wait, no fiber switch.  If invalidation arrives concurrently
from another backend, the writer side of the RCU swaps in a new
snapshot at the next safe epoch.

If the relcache misses, we have to load the catalog tuple, which
is an I/O.  That's a `dispatch()`:

```c
pg_class_t out;
int rc = xtc_call(syscache_load,
                  &(syscache_req_t){.oid = rel_oid},
                  &out, /*timeout_ns=*/250 * 1000 * 1000);
```

`xtc_call` is the wterl-style sugar: it's a `xtc_oneshot` channel
backed by an internal worker pool that handles syscache I/O.
While we wait, the reactor runs other sessions.

### 14.5 The big read: io_uring batched, dependent reads chained

Now the executor walks the plan.  On `orders`, the seqscan needs
N heap pages.  Old PG would issue `read()` per page (or use the
new AIO with `pgaio_io_acquire` / `PgAioWaitRef`).  On xtc the
seqscan declares an **`xtc_io_stream`** (analogue of PG's
`read_stream.c`):

```c
xtc_io_stream_t *s = xtc_io_stream_open(orders_smgr, blkno_lo, blkno_hi,
                                        XTC_IO_DIRECT | XTC_IO_PREFETCH);
for (;;) {
    xtc_io_buf_t *buf;
    int rc = await(xtc_io_stream_next(s, &buf)); /* parks if no buf ready */
    if (rc == XTC_E_EOF) break;
    process_page(buf);
    xtc_io_buf_put(buf);                          /* return to pool */
}
xtc_io_stream_close(s);
```

Under the hood:

- The stream maintains a sliding window of `prefetch_depth`
  outstanding io_uring SQEs.
- Each `xtc_io_stream_next` is `await`-only when the window is
  drained -- most calls return immediately because the next
  buffer is already complete.
- On a 32-reactor box, eight other sessions on the same reactor
  can be making the same calls; their fibers interleave
  *naturally* on this reactor as their CQEs arrive.  No thread
  context switch: just fiber switches at ~30 ns each.
- If io_uring is unavailable (configure-time), the same code
  compiles unchanged but `xtc_io_submit` posts to a worker pool
  that does blocking pread -- the PG `method_worker.c` shape,
  running as ordinary `xtc_proc`s.

### 14.6 Locking the rows we're going to read

For the FROM clause we need shared (predicate) locks on the heap
pages we read.  Each page lock goes through the lock manager:

```c
xtc_lock_h_t h;
int rc = await(xtc_lock_get_async(
                bk->locker,
                &(xtc_lock_key_t){.oid = orders_oid, .page = blkno},
                XTC_LOCK_R,
                XTC_LOCK_F_NOWAIT, &h));
```

In the common case (no contention) `xtc_lock_get_async` completes
synchronously; `await` returns without parking.  Under contention
the request enters the wait list, the incremental deadlock
detector adds the edge `(bk->locker -> holder)`, and if the cycle
search is clean the fiber parks on a `xtc_notify` attached to the
lock.  When the holder releases, the notify fires, the reactor
reschedules the waiting fiber, and `await` returns.  If the cycle
search found a deadlock, the policy picks a victim; the chosen
victim receives a mailbox kill envelope and unwinds at its next
`XTC_CHECK_CANCEL()`, releasing all its locks; this backend then
acquires.  If we *are* the victim, `await` returns
`XTC_E_DEADLOCK` and the txn-runner retries the whole transaction.

Aggregation, sort, limit -- all CPU.  `xtc_yield()` is sprinkled at
reduction-counter checkpoints inside the executor so a long
aggregation cooperates with other backends on the same reactor.

### 14.7 Sub-query for the UPDATE: an `async()` value

The UPDATE's `IN (SELECT customer_id FROM recent_logins)` doesn't
depend on the outer plan, so the planner emits it as a speculative
async subquery:

```c
xtc_task_t *t_subq = async(exec_subquery_recent_logins(plan->subq));
/* ... outer setup, scanning customers table head ... */
int64_t *ids; size_t nids;
await_into(t_subq, &ids, &nids);   /* await with out-params */
```

With fiber-mode `async()` ((S)12.1) this looks just like the
user's sketch: a value we kick off, do other work, then await.
The subquery runs as its own fiber on the same reactor; the
executor never blocks on it.

### 14.8 The UPDATE: write locks, WAL, fsync

For each row to update the executor takes `XTC_LOCK_W` on the
heap page.  If we already have `XTC_LOCK_R` on that page from
the SELECT scan above, we **promote**:

```c
rc = xtc_lock_promote(bk->locker, h, XTC_LOCK_W);
```

The promotion may deadlock with another backend that also holds R
and wants to promote.  The detector catches this immediately on
the wait edge insertion ((S)13.6).

WAL writes use `xtc_io_uring`'s linked SQE feature (or its
emulation on epoll/IOCP): one SQE for the WAL write, a linked SQE
for the fsync, with the completion not delivered until both
retire:

```c
xtc_io_op_t ops[2] = {
    { .kind = XTC_IO_PWRITE, .fd = wal_fd, .buf = wal_rec, ... },
    { .kind = XTC_IO_FSYNC,  .fd = wal_fd, .link_to_prev = true },
};
int64_t lsn;
await(xtc_io_submit_chain(ops, 2, &lsn));
```

While this fiber is parked waiting for the fsync, the same
reactor handles I/O completions for *every other backend on that
reactor.*  This is the entire point.

### 14.9 COMMIT: arena drop, lock release, reply

```c
/* commit: drop the txn arena; release all locks; reply OK */
xtc_lock_release_all(bk->locker);   /* fast path: walk per-locker list */
xtc_alloc_ctx_delete(bk->txn_ctx);  /* one call frees the entire txn's memory */
await(xtc_io_submit(&send_ok_op));
```

At this point the backend mailbox is empty, the proc is idle,
fiber stack is recycled to the per-reactor slab, txn arena is
recycled, lock-list cells are recycled.  No allocator calls
except slab pops.

### 14.10 What if a piece of the world is down?

Three scenarios show how the orchestration layer earns its keep.

1. **Backend crashes** (NULL deref in a UDF, or guard-page stack
   overflow).  `SIGSEGV` is caught on the per-reactor
   `sigaltstack`.  The supervisor for the backend gets a
   `{'EXIT', backend_pid, segv}` message, applies its
   `simple_one_for_one` strategy, and a new clean `xtc_proc`
   accepts the next connection.  No other session affected
   because no global state was corrupted -- every per-session
   datum lived inside the dead proc's arena.
2. **A reactor's I/O backend stalls** (e.g. an io_uring CQE storm
   we can't drain in time).  Other reactors steal tasks from its
   run queue (Tokio shape).  If the stall exceeds
   `dd_suspicious_ms` the deadlock detector triggers a periodic
   sweep -- it won't be a deadlock, but the sweep surfaces the slow
   reactor in `xtc_log` for ops to see.
3. **The whole executor wedges.**  The two-process supervisor at
   the very top notices the executor heartbeat stop, kills the
   child, restarts it.  Connections drop; clients reconnect; we
   carry on.

### 14.11 What changed vs the process-per-backend world

For the same SQL query:

| Aspect | Process-per-backend PG | xtc-on-PG |
|---|---|---|
| Cost of a session | one fork, private memory map, ~1 MB resident | one `xtc_proc` (fiber + small struct), ~64 KiB resident |
| Cost of an `await` | not applicable (block in syscall) | ~30 ns fiber switch |
| Sessions per box at p99 SLA | hundreds | tens of thousands (target) |
| Where session state lives | scattered global variables | one `xtc_proc` user-data struct |
| How `BEGIN` allocates | `MemoryContext` | `xtc_alloc_ctx` (delegates to MemoryContext if PG-embedded) |
| ProcArray snapshot | LWLock-protected scan | `xtc_lrlock` wait-free read |
| Relcache lookup | LWLock + invalidation | `xtc_rcu` epoch read |
| Heap I/O | `pgaio_io_acquire` + `PgAioWaitRef` wait | `xtc_io_submit` + `await` |
| Page lock | LWLock (no DD) or heavyweight LM (own DD) | `xtc_lock_get_async` + incremental DD |
| WAL fsync | sync syscall | linked io_uring SQE chain, fiber parks |
| Deadlock detection | PG heavyweight LM, periodic | incremental (ns-scale) + periodic safety net |
| Cancellation | `CHECK_FOR_INTERRUPTS()` peppered in code | `XTC_CHECK_CANCEL()` at every await + abort-source for fast-track |
| Crash recovery | postmaster forks a new backend | `xtc_supervisor` restarts the proc |
| Memory cleanup on crash | `MemoryContextDelete(TopMemoryContext)` | proc arena drop -- same idea, smaller blast radius |

---

## 15. Observability, tracing, statistics

A database foundation that you can't see into is a database
foundation you can't operate.  The threaded model makes this
*harder*, not easier, than the process-per-backend world: you can
no longer attach `strace` to a backend and see one session's
syscalls.  We compensate by building observability into every
layer from day one.

Four things, all designed together so they share data structures:

### 15.1 Tracing (W3C Trace Context, OpenTelemetry-compatible)

Every `xtc_task` carries a 20-byte trace context (16-byte trace
ID + 8-byte span ID + 1-byte flags).  Context propagates
automatically:

- `async(EXPR)` and `xtc_proc_spawn` copy the parent's context
  into the child task and start a child span.
- `xtc_send`, `xtc_call`, `dispatch()` carry the context as a
  reserved envelope header.
- `xtc_io_submit` records an I/O span linked to the calling
  task's span, with start/end timestamps.
- Lock-manager waits, deadlock-detector cycles, supervisor
  restarts, and abort-source firings all become spans with
  the relevant attributes (`xtc.lock.mode`, `xtc.dd.victim`,
  `xtc.proc.exit_reason`).

The trace API is small:

```c
xtc_span_t s;
xtc_span_begin(&s, "plan.relcache_lookup",
               XTC_SPAN_KIND_INTERNAL, NULL);
xtc_span_set_attr_int (&s, "oid", oid);
xtc_span_set_attr_str (&s, "relname", relname);
xtc_span_end_ok (&s);
/* or: xtc_span_end_err(&s, XTC_E_NOTFOUND); */
```

Under the hood spans are small (cacheline-sized) records ring-
buffered per-loop and drained to an exporter task.  Sampling is
head-based by default (decide-once at the root) but tail-based
sampling is a configure-time option for environments that want
to keep traces only for slow or error queries.

**Pluggable exporters**, configure-time picked:

- `xtc_export_otlp` -- OTLP/gRPC or OTLP/HTTP to any
  OpenTelemetry collector.
- `xtc_export_jaeger` -- native Jaeger Thrift.
- `xtc_export_zipkin` -- Zipkin v2 JSON.
- `xtc_export_log` -- spans serialized to `xtc_log` for
  development.
- `xtc_export_null` -- spans built and discarded (still useful
  for the per-task histograms in 15.2 because span timings feed
  them).

### 15.2 Per-task latency histograms

Every task class has a name (`xtc_proc_opts_t.name`).  The
runtime maintains an HdrHistogram per `(task_class, span_name)`
pair, recording wall-clock duration of every span.  The
resolution is microseconds, range 1 us ... 1 hour, three
significant digits -- ~2 KB per histogram, recycled to a slab.

Queryable live:

```c
xtc_lat_snapshot_t snap;
xtc_lat_snapshot_take("backend.", &snap);
/* iterate snap.entries: name, count, p50, p95, p99, p99.9, max */
```

Exposed by:

- `xtc_stat_dump` (15.3) for one-shot inspection.
- The OTLP exporter (15.1) as histograms (`OTLP_HISTOGRAM`).
- A built-in Prometheus textfile exporter for ops who want it
  scraped (`xtc_export_prom`, configure-time).
- A built-in JSON-over-Unix-socket admin endpoint at
  `$XTC_RUNTIME_DIR/stat.sock` so `xtcadmin stat` works without
  network access.

### 15.3 `xtc_stat_*` -- the live introspection table

This is the `pg_stat_activity` analogue.  A single function:

```c
int xtc_stat_dump(xtc_stat_filter_t *f, xtc_stat_view_t **out);
void xtc_stat_view_free(xtc_stat_view_t *);
```

Returns a snapshot containing:

- Every `xtc_proc`: pid, name, state (running/runnable/parked/
  receiving/blocked-on-io/blocked-on-lock), current span, mailbox
  depth, memory consumption, reactor assignment.
- Every `xtc_loop`: id, run-queue length, deque length, recent
  steal counts, last poll latency, current task.
- Every `xtc_lock_mgr` shard: depth, waiter count, oldest
  waiter age, hottest object.
- The full `xtc_lock_dd_graph` (waits-for graph) at the moment
  of the snapshot.
- Top-N tasks by allocated memory, by spans-per-second, by CPU
  time consumed in the last `stat_window_ms`.
- Active supervisor children with restart counters.
- Channel depth and lag for every named channel.

The snapshot is a *consistent point-in-time view* assembled by
broadcasting a `STAT_DUMP_REQ` to every loop, awaiting all
responses, and merging.  Latency is bounded by the slowest
loop's poll cycle (sub-millisecond in steady state).  Read
cannot stall a loop -- each loop fills its slice from local
state without a global lock.

A companion command-line tool `xtcadmin` understands the snapshot
format and prints it as a `top`-style live view, an inspector for
one specific PID, or a wait-graph diagram.  This is the first
tool a production operator reaches for; treat it as part of the
product.

### 15.4 Flight recorder

Each loop maintains an always-on ring buffer of the last
`flight_recorder_events` events (default 64 Ki):

- Task scheduled / unscheduled / completed.
- I/O submission and completion.
- `xtc_send` and `xtc_recv`.
- Lock acquired / released / waited.
- Cancellation observed.
- Span begin / end.
- Allocation > `flight_alloc_threshold`.

Events are 32 bytes each (timestamp + event class + tagged
union).  ~2 MiB per loop at default size.  In a core dump or
live `xtc_stat_dump(..., .flight_recorder = true)`, the recorder
is the single most useful artefact for postmortem.

A crash dumper (registered as a SIGSEGV/SIGBUS/SIGFPE last-
resort handler on the alt-stack) writes the flight recorder of
every loop to `$XTC_RUNTIME_DIR/crash-<pid>.flt` before
re-raising.  Companion tool `xtcdump` prints, filters,
time-sorts.

### 15.5 USDT / eBPF probes

Every hot-path event has a USDT probe.  We ship a `xtc.d`
DTrace script and a `xtc.bt` bpftrace script as examples.
Probe points (selected):

- `xtc:::task_schedule(pid, loop_id, span_id)`
- `xtc:::task_complete(pid, loop_id, duration_ns)`
- `xtc:::lock_wait_begin(locker, key, mode)`
- `xtc:::lock_wait_end(locker, key, granted, wait_ns)`
- `xtc:::dd_cycle_detected(victim, cycle_len)`
- `xtc:::reactor_stall(loop_id, stall_ns, current_task)`
- `xtc:::io_submit(op, fd, span_id)` /
  `xtc:::io_complete(op, result, latency_ns)`
- `xtc:::send(from_pid, to_pid, msg_kind)`
- `xtc:::sup_restart(supervisor_pid, child_pid, reason)`

Probes are zero-cost when no consumer is attached (compiled to
NOPs via libstapsdt / SystemTap).  Required-on for Tier 1 builds.

### 15.6 Logging (`xtc_log`) revisited

(S)2.4.5 already specified `xtc_log` as a per-loop ring buffer with
a single drain task and a per-task `errcontext` chain.  Two
upgrades for production use:

- **Structured.** Every log record is a CBOR map; sinks decide
  whether to render as JSON, plain text, or journald native.
  No printf-string-search regressions.
- **Trace-correlated.** Every record carries the current
  trace/span ID.  In Grafana / Jaeger / your-tool-here you can
  jump from a span to its log lines and back.

Log levels: `DEBUG5` ... `DEBUG1`, `INFO`, `NOTICE`, `WARNING`,
`ERROR`, `FATAL`, `PANIC` (matches PG `elog`/`ereport`
severity).  Per-module levels at runtime via `xtc_cfg`.

### 15.7 Where this lives

```
src/ptc/obs/
|--- trace.c, trace_ctx.c           <- spans + W3C context
|--- export_otlp.c, export_jaeger.c, export_zipkin.c,
|   export_log.c, export_null.c, export_prom.c
|--- lat.c                          <- per-task HdrHistograms
|--- stat.c                         <- live snapshot
|--- flight.c                       <- flight recorder
|--- probes.h                       <- USDT probe declarations
\--- admin.c                        <- unix-socket admin endpoint

src/inc/xtc_obs.h                  <- public API
bin/xtcadmin/                      <- CLI
bin/xtcdump/                       <- crash-dump pretty-printer
```

Observability is a first-class subsystem on the same footing as
the lock manager.  It lands in **M3** (basic spans + `xtc_log`),
**M5** (cross-loop correlation), **M9** (`xtc_stat_dump`),
**M11** (HdrHistograms + flight recorder), **M14** (full
exporters + admin tools).

---

## 16. The blocking-call contract

The most dangerous bug in any reactor system is a task that
blocks the reactor.  One `getaddrinfo()`, one `pthread_mutex_lock`
on a heavily-contended pthread mutex, one `read()` from an NFS
mount that hangs -- and every other task on that reactor stalls.
In process-per-backend PG this never matters; one slow backend
doesn't affect the others.  In threaded PG it is *the* failure
mode.

We address it on three fronts: a documented contract, a runtime
escape hatch, and a stall detector with teeth.

### 16.1 The contract

> Code running on an `xtc_loop` must not call any blocking
> syscall, blocking library function, or non-cooperating lock.
> If a task must perform such an operation, it must enclose it
> in `xtc_block_in_place { ... }` or use `xtc_spawn_blocking`.

This is enforced three ways:

1. **Lint** (`dist/s_blocking`).  Greps for raw uses of
   `pthread_mutex_lock`, `pthread_rwlock_*`, `pthread_cond_*`,
   `sem_wait`, `usleep`, `sleep`, `nanosleep`, `select`,
   `poll`, `epoll_wait`, `recv`, `send`, `read`, `write`,
   `pread`, `pwrite`, `fsync`, `getaddrinfo`, `gethostbyname`,
   `dlopen`, `flock`, `fcntl(F_SETLKW)`, etc., outside `os/`,
   `compat/`, and explicitly tagged escape blocks.  Failures
   block the build.
2. **Annotation.**  Functions known to block carry
   `XTC_BLOCKING` in their declaration; the lint understands
   this and demands an escape block at every call site.
3. **Runtime detection** -- the reactor-stall detector (16.4).

### 16.2 `xtc_block_in_place` -- in-place escape

For short blocking sections inside a task that's mostly
cooperative:

```c
int result;
XTC_BLOCK_IN_PLACE {
    /* we are now on the blocking pool, NOT the reactor */
    result = legacy_sync_call(args);
}
/* back on the reactor */
use(result);
```

Mechanics: the macro saves the calling fiber's reactor
assignment, hands the fiber off to a *blocking-pool worker
thread*, executes the block, then re-pins the fiber back to its
original reactor (or another, by least-loaded policy).  The
original reactor continues running other tasks while the block
is in flight.  Cost: two fiber switches plus a context-handoff;
on the order of microseconds.  The block must not call any
`xtc_*` API itself except `xtc_log` and `xtc_alloc_*` -- this is
linted.

### 16.3 `xtc_spawn_blocking` -- dedicated blocking task

For longer-running blocking work (compression of a large blob,
parsing of a multi-MB SQL string, calling into an FDW that does
blocking RPC):

```c
xtc_task_t *t = xtc_spawn_blocking(do_legacy_work, &args);
/* ... do something else on the reactor ... */
int rc = await(t);
```

Under the hood the new task lives on the blocking pool from
creation to completion.  `await(t)` from the reactor side is
`xtc_future_await` and parks the calling fiber as usual; no
special coordination.

### 16.4 The blocking pool

A distinct pool of OS threads (default `min(__os_ncpus() * 2,
128)`, configurable via `blocking_pool_size`).  Threads are
real pthreads with full kernel scheduling -- unlike reactor
threads they may block, hold pthread mutexes, do synchronous
syscalls.

Governance:

- A bounded global queue feeds the pool; full queue makes
  `xtc_spawn_blocking` either park the caller (default) or
  return `XTC_E_RESOURCE` (`block_pool_full=error`).
- Pool threads are themselves observable via `xtc_stat_dump`
  (one row per worker, current task, current call site).
- A separate `priority_blocking_pool` for latency-critical
  blocking work (WAL fsync, etc.) so a noisy FDW can't starve
  durability operations.

### 16.5 Reactor-stall detector

Every reactor's main loop records a wall-clock timestamp before
calling each task's continuation and again after.  A *watchdog
task* on a separate pthread (the same one that drives
`os_signalfd`) wakes every `stall_check_ms` (default 50 ms) and
compares each loop's last-update timestamp against now.  If a
loop has been in one task for more than `stall_threshold_ms`
(default 100 ms) the watchdog:

1. Emits a `reactor_stall` USDT probe (15.5).
2. Logs a WARNING with the loop ID, the offending task name,
   the current span, and a backtrace (libbacktrace) of the
   stalled fiber's stack.
3. Increments `xtc_stat.reactor.stalls_total`.
4. If `stall_action=panic` (default off), aborts the executor
   so a supervisor restart provides clean state.
5. If `stall_action=steal` (default on), other reactors
   immediately start aggressive stealing from the stalled
   loop's deque so the *other* tasks on that loop continue
   running on healthy reactors.

This is what catches the bugs the lint missed.  In production
the alert ("reactor stall") is a P1 page; the log line names
the culprit.

### 16.6 `xtc_compat_pthread.h` -- transparent compat for legacy code

An opt-in header that `#define`s pthread primitives to xtc-aware
shims:

- `pthread_mutex_lock(m)` -> try-fast-path; if blocked, switch
  to the blocking pool, lock, switch back.
- `pthread_cond_wait(c, m)` -> same; the wait is on the blocking
  pool with the reactor freed.
- `usleep(us)` -> `xtc_sleep_us(us)` (timer-wheel based).
- `read/write/recv/send/...` on a fd we recognize -> route
  through `xtc_io_submit` instead of blocking.

Including this header in legacy code (a contrib module, an
FDW, glue from a vendored library) makes most of it
*automatically* cooperate with the reactor without a rewrite.
The edge cases that don't (e.g. code that does `pthread_create`
itself, or that takes a pthread mutex in a destructor) still
need manual conversion, but the bulk is mechanical.

This header is the single biggest win for porting existing code
bases.  It deserves its own `docs/compat-pthread.md`.

### 16.7 Where this lives, milestone

```
src/ptc/block/
|--- in_place.c                    <- XTC_BLOCK_IN_PLACE
|--- spawn_blocking.c              <- xtc_spawn_blocking
|--- pool.c                        <- blocking pool worker threads
|--- stall.c                       <- reactor-stall detector
\--- compat_pthread.c              <- the shim implementation

src/inc/xtc_block.h, xtc_compat_pthread.h
dist/s_blocking                   <- the lint
```

Lands in **M5** (basic stall detector with the multi-loop
executor), **M9** (`xtc_block_in_place` + `xtc_spawn_blocking` +
blocking pool), **M14** (`compat_pthread.h` + the lint at full
strength).

---

## 17. Hooks framework

Extensions are how a database stays alive across decades.
PostgreSQL's success owes as much to its hook surface (executor
hooks, planner hooks, `ProcessUtility_hook`, `ClientAuthentication_hook`,
~30 others) as to its core engine.  The current design is
gloriously simple: a global function pointer, set by an
extension's `_PG_init`, called by the core.  In a threaded
world this design is incorrect at every level: globals
race, ordering between extensions is undefined, an extension's
crash takes everything down.

We replace it with a typed, versioned, threadsafe hook framework
that is *the* mechanism by which the runtime is extended over
time -- see also (S)18 (Longevity) for why this matters for
change management.

### 17.1 Concept

A **hook** is a named, typed extension point with a defined
signature, a defined ordering policy, and a defined termination
policy.  Extensions register handlers; the runtime calls the
chain.  Examples (for a database server built on xtc):

- `pg.executor.run` -- called per query, decorate-style (each
  handler may modify the running state, all are called).
- `pg.client.auth` -- called per connection, stop-on-first
  (first handler that returns `XTC_AUTH_OK` or `XTC_AUTH_DENY`
  decides).
- `pg.utility.run` -- called per `ProcessUtility`, replace-style
  (a handler may consume the call, stopping the chain).
- `pg.planner.optimize` -- decorate-style.
- `xtc.proc.spawn` -- called when any `xtc_proc` is spawned;
  observe-only (handlers cannot modify, used by tracing).

Extensions use the same machinery for their own internal hooks.

### 17.2 Public API

```c
/* Define a hook.  Done once at runtime startup or by an extension. */
int xtc_hook_define(const char *name,
                    const xtc_hook_sig_t *sig,
                    xtc_hook_policy_t policy,
                    xtc_hook_h_t *out);

/* Register a handler.  priority orders handlers; lower runs earlier. */
int xtc_hook_register(xtc_hook_h_t hk,
                      const char *owner,         /* extension name */
                      uint16_t version,          /* extension SemVer minor */
                      int32_t priority,          /* 0 = default */
                      xtc_hook_fn_t fn,
                      void *user_data,
                      xtc_hook_reg_t *out);

/* Unregister.  Safe under contention; the chain uses RCU. */
int xtc_hook_unregister(xtc_hook_reg_t reg);

/* Invoke the chain.  args/result types must match the hook signature. */
int xtc_hook_call(xtc_hook_h_t hk, void *args, void *result);

/* Introspection. */
int xtc_hook_list(xtc_hook_h_t hk, xtc_hook_info_t **handlers, int *n);
```

Policies:

- `XTC_HOOK_DECORATE` -- all handlers run, in priority order; each
  may mutate `args` and `result`.
- `XTC_HOOK_REPLACE` -- handlers run until one returns
  `XTC_HOOK_CONSUMED`; the rest are skipped.
- `XTC_HOOK_OBSERVE` -- all handlers run; mutations to `args`
  /`result` are dropped by the framework (defensive copy in
  debug builds).
- `XTC_HOOK_FIRST_OK` -- handlers run until one returns
  `XTC_OK`; result is that handler's result.

### 17.3 Hook chains use RCU

The handler list is an `xtc_rcu`-protected array.  Calls are
wait-free; registration/unregistration costs an epoch.  This
is a primary consumer of `xtc_rcu` ((S)2.4.4 / M13a) and one of
the reasons RCU is mandatory rather than optional.

### 17.4 Crash isolation

Handler invocation is wrapped in:

- An `xtc_abort_source` so a misbehaving handler can be
  cancelled if the call exceeds `hook_handler_timeout_ms`
  (default 5 s).
- A `setjmp`/`longjmp` perimeter for `XTC_HOOK_OBSERVE`
  handlers -- a `longjmp` out of an observe handler is caught
  and turned into a logged error rather than corrupting the
  caller.
- A try/catch for `SIGSEGV` etc. when `--with-handler-fault-
  isolation` is enabled (Linux only, uses signalfd +
  process-wide handler).  An observe handler that segfaults
  is *unregistered* and the call continues; a decorate or
  replace handler that segfaults aborts the call with
  `XTC_E_HOOK_FAULT`.  In either case the supervisor sees a
  WARNING, not a crash of the executor.

### 17.5 Versioning and capability negotiation

Each hook signature is versioned:

```c
/* xtc/inc/hooks/pg_executor_run.h -- generated */
#define PG_EXECUTOR_RUN_HOOK_NAME    "pg.executor.run"
#define PG_EXECUTOR_RUN_HOOK_SIG_V1  { ... arg/return shapes ... }
#define PG_EXECUTOR_RUN_HOOK_SIG_V2  { ... v2 with extra field ... }

/* runtime declares which versions it understands */
static const xtc_hook_sig_set_t pg_executor_run_supported = {
    .versions  = { PG_EXECUTOR_RUN_HOOK_SIG_V1, PG_EXECUTOR_RUN_HOOK_SIG_V2 },
    .preferred = 2,
};
```

An extension built against v1 still registers cleanly against
a runtime that supports v2; the framework presents the v1 view
to the handler, fills in defaults for the new fields.  When the
runtime drops v1 (per the deprecation policy in (S)18) the
extension fails to register with a clear error pointing at the
rebuild instructions.

### 17.6 Per-extension accounting

`xtc_hook_register` takes the extension name; the framework
attributes:

- CPU time spent in this extension's handlers (via the span
  framework, 15.1).
- Memory allocated by this extension (via a per-extension
  `xtc_alloc_ctx`).
- Number of hook faults / timeouts.

Queryable via `xtc_stat_extensions()`.  Lets ops disable a
slow extension based on data, not folklore.

### 17.7 Where this lives, milestone

```
src/ptc/hook/
|--- hook.c                        <- define / register / call / unregister
|--- hook_chain.c                  <- RCU-protected handler arrays
|--- hook_isolate.c                <- timeout + abort-source + fault catch
|--- hook_version.c                <- signature negotiation
\--- hook_account.c                <- per-extension accounting

src/inc/xtc_hook.h
src/inc/hooks/                    <- typed signature headers, generated
dist/s_hooks                      <- generates hooks/*.h from *.in declarations
```

Lands in **M9** (basic API + decorate/replace/observe policies)
and **M13a** (RCU integration + isolation + versioning).

---

## 18. Longevity and change management

The library has to live for decades.  Postgres is 28 years old
and counting; xtc as its underpinning needs the same horizon.
This section is the *contract* the project makes with its users
about how it will evolve, and the mechanism by which we honour
it.

Four pillars: **stable surface**, **mechanical change**,
**ratchets that only tighten**, **deprecation with deadlines**.

### 18.1 SemVer and ABI promise

Versioning is `MAJOR.MINOR.PATCH`:

- **PATCH** (`1.4.x`).  Bug fixes only.  Same ABI.  Same on-
  disk format.  Same wire format.  Same tracing-span shape.
  Same lint surface.  Drop-in.
- **MINOR** (`1.x.0`).  New features, new APIs, new hooks.
  ABI is *additive only*: nothing removed, nothing renamed,
  nothing changes in behaviour for code compiled against the
  prior minor.  New `XTC_E_*` codes only at the end of the
  enum; existing codes never change value.  New `xtc_cfg`
  knobs.  New lock modes never inserted in the middle of the
  enum.
- **MAJOR** (`x.0.0`).  Breaking changes allowed.  Cadence is
  intentionally slow -- we target one major every 3-5 years.
  An LTS designation on the previous major is committed for
  at least 18 months past the new major's release.  Migration
  guide and `xtc-migrate-1to2` tool ship with the major.

ABI stability is enforced by **symbol versioning** (`.symver`)
on platforms that support it (Linux glibc, Solaris, FreeBSD).
On Windows, by stable ordinals + a never-rewritten `xtc.def`.
On macOS, by careful curation of exported symbols + a
`-current_version` / `-compatibility_version` matched to SemVer.

A `dist/s_abi` checker runs on every release tag:

- Reads the previous tag's exported-symbol set.
- Diffs against the current build.
- Removed or renamed symbols on a non-major bump fails the
  release.
- Changed function signatures on a non-major bump fails the
  release.
- New symbols on a patch bump fails the release.

This catches the entire class of "oops we broke ABI in a
patch" mistakes that have plagued every C library ever.

**STATUS 2026-09 -- THE PROMISE ABOVE WAS NOT KEPT, AND THE GATE THAT
WOULD HAVE CAUGHT IT DOES NOT EXIST.**  An external review measured the
public structs across `v1.0.0 -> HEAD` by compiling a
`sizeof`/`offsetof` probe against both header trees.  Two classes of
break are present:

- APPENDED fields (an old caller's SMALLER struct is read out of
  bounds): `xtc_proc_opts_t` 40->56, `xtc_sup_opts_t` 24->32,
  `xtc_app_opts_t` 48->64, `xtc_tls_opts_t` 48->120.  Appending to a
  CALLER-ALLOCATED struct is not binary compatible merely because zero
  is the intended default for the new fields.
- INSERTED fields, which is worse because existing members MOVE:
  `xtc_proc_info_t` 72->80 (fields inserted at offset 24, shifting all
  six `mbox_*` members by 8) and `xtc_svr_callbacks_t` 40->48
  (`handle_continue` inserted BEFORE `terminate`, moving it 32->40).
  `__fill_proc_info` opens with `memset(info, 0, sizeof *info)`, so
  that is an out-of-bounds WRITE into a 1.0.x caller's 72-byte buffer,
  usually its stack frame; and `s->cb = *cb` copies 48 bytes from a
  40-byte object, after which the old caller's `terminate` pointer is
  read as `handle_continue` and CALLED THROUGH THE WRONG PROTOTYPE.

For contrast, the shape that IS compatible: `xtc_io_event_t` stayed 16
bytes because the new `fd` landed in existing tail padding.

None of the mechanism described above exists: there is no `dist/s_abi`,
no `dist/pubdef.in`, no `test/compat/`, and `dist/libxtc.map` leaves
symbols UNVERSIONED by design.  `test/m0/test_docs_abi.sh` only grepped
the doc for vocabulary, so it passed throughout.  (It now checks that
every tool and path the ABI doc CITES actually exists, which is
mechanically checkable and would have caught the fiction -- but it still
does not compare layouts.)

Consequence for consumers, documented in docs/KNOWN_ISSUES.md: recompile
against the matching minor; the SONAME is not a licence to swap the
library under a pre-built binary.

The fix is an API change and therefore NOT a patch release: either a
leading size/version member per options struct (the caller declares what
it compiled against) or `_ex` entry points -- the same mechanism (S)18.1
already prescribes for the frozen lock layer.  Until then the honest
statement is that 1.x is SOURCE compatible and only ADDITIVELY binary
compatible where a struct's layout did not move.  A layout ratchet
(`pahole`/`abidiff` against the previous tag, or a
`_Static_assert(sizeof(T) == N)` table) should land WITH that fix, or
the next one lands the same way.

### 18.2 Capability bits and feature flags

Applications never check version numbers.  They check
*capabilities*:

```c
if (xtc_have_capability("io_uring")) { ... }
if (xtc_have_capability("hooks.v2")) { ... }
if (xtc_have_capability("lock.intent_modes")) { ... }
```

Capabilities are strings declared in `dist/capabilities.in` and
compiled into the binary.  Adding a capability is a **minor**
bump; removing one is a **major** bump.  Capabilities are
exposed to extensions through the hook-registration return
value and to operators through `xtc_stat_dump`.

Why capabilities and not feature macros?  Macros are
compile-time and assume the library you ship against is the
library you run against.  Capabilities work even when xtc is a
shared library swapped under the application without a
recompile -- the precise scenario for long-lived servers.

### 18.3 Mechanical change as doctrine

Structural change to the codebase happens through `dist/`
tools, not by hand.  This is the BDB / DBSQL discipline turned
up to eleven.  The full set of generators:

| Tool | Generates / enforces | Why mechanical |
|---|---|---|
| `dist/s_include` | `inc/*_ext.h` from `PUBLIC:` markers | Function prototypes can't drift from definitions |
| `dist/s_async`   | `xtc_async_decls.h` typed wrappers | Async dispatch is type-checked at compile time |
| `dist/s_cfg`     | `xtc_cfg_ids.h`, GUC name/type registry | Config is registered, validated, enumerable |
| `dist/s_hooks`   | `hooks/*.h` typed signature headers | Hooks are versioned, can't be redefined silently |
| `dist/s_globals` | Lint: forbid bare `static`/`_Thread_local` outside `os/` | No new shared globals slip in |
| `dist/s_signals` | Lint: forbid raw signal API outside `os_signal.c` | Signal discipline is enforced |
| `dist/s_blocking`| Lint: forbid raw blocking syscalls outside `os/`+`compat/` | The blocking-call contract ((S)16) is enforced |
| `dist/s_noalloc` | Lint: forbid allocations in `XTC_NOALLOC` files | Hot path stays allocation-free |
| `dist/s_meson`   | `meson.build` from `srcfiles.in` | Build files can't diverge between autoconf and meson |
| `dist/s_abi`     | `xtc.symver` from `pubdef.in`; ABI diff at release | ABI promise ((S)18.1) is mechanically enforced |
| `dist/s_doc`     | Reference docs from source | Docs can't drift from code |
| `dist/s_migrate` | Migration scripts when a major bumps | Rewrites in user code are scripted |
| `dist/s_tags`    | ctags/etags | Editor navigation works |

**The doctrine:** if you find yourself making the same change
in twelve files, write a `dist/s_*` tool instead.  Every script
is documented at the top with its inputs, outputs, and
correctness criterion.  Every script has a unit test in
`test/dist/`.  A change to a generator is a structural change
to the codebase reviewed with the same care as a change to the
event loop.

### 18.4 Ratchets that only tighten

Four **ratchet files** in `dist/ratchets/`:

- **`globals.txt`** -- the set of legacy bare `static`/
  `_Thread_local` declarations grandfathered in.  Lints fail if
  any new ones appear; PRs that *remove* lines are encouraged.
  Goal: file size monotonically decreases to zero.
- **`coverage.json`** -- line and branch coverage per file.
  CI fails if a file's coverage drops below the recorded
  number.  The recorded number is updated only when a PR
  *raises* coverage.
- **`p99.json`** -- per-bench p99 latency.  CI fails if any
  bench regresses by more than `regression_budget` (default
  5%).  Recorded numbers update on tagged releases only.
- **`alloc.txt`** -- the maximum allocations per task in each
  worked-example test.  Ratchet down only.

These files are committed.  They are *the* mechanism that
prevents slow rot.  In ten years, the globals ratchet will
either be empty (we won) or have a clear list of legacy
shame (we know what to fix).

### 18.5 Deprecation lifecycle

A five-stage lifecycle for any API we want to remove.  Each
stage is one minor release at minimum:

| Stage | Behaviour | Compiler/runtime signal |
|---|---|---|
| 1. Live | Documented, supported. | Nothing. |
| 2. Soft-deprecated | Documented, supported. | `XTC_DEPRECATED_SOFT` attribute -> compiler note. Doc note. |
| 3. Deprecated | Supported, discouraged. | `XTC_DEPRECATED` attribute -> compiler warning.  `xtc_cfg.warn_deprecated` (default `true`) logs runtime use. |
| 4. Default-off | Compiles only with `-DXTC_ENABLE_DEPRECATED`.  Runtime behaviour unchanged. | Build error without the flag. |
| 5. Removed | Header `#error`'d; symbol absent. | Build error always.  Migration tool referenced in error text. |

Minimum total span: 5 minor releases (~2 years at our intended
cadence).  Documented on the wiki per API.  Every removed
function has a documented replacement.

### 18.6 Compat test suite -- the past keeps working

`test/compat/` contains compiled-and-runnable copies of every
worked example from every prior 1.x release.  CI builds them
against the *current* source.  They must continue to compile
and pass.  This is the strongest possible statement of "we
meant it about ABI stability."

When a major bump happens, the suite forks: `test/compat/1.x/`
freezes; `test/compat/2.x/` starts populating.  The 1.x suite
stays in CI for the duration of the LTS commitment.

### 18.7 Trace-shape stability

An often-overlooked dimension of "compat": dashboards,
alerts, and runbooks bind to span names and attributes.  We
commit to:

- Span names are stable across minors.  Renaming is a major
  change.
- New attributes may be added in a minor.  Removing or
  renaming attributes is a major change.
- New span kinds (new hooks, new subsystems) may be added in
  a minor.

A `test/trace_compat/` suite captures the span shape from a
set of canonical workloads at each release tag and diffs
against the current build.  Diffs without a `RELEASE.md`
entry justifying them block the release.

### 18.8 On-disk and wire formats

Though xtc itself doesn't define on-disk database formats (PG
does), it defines:

- The flight-recorder dump format (`*.flt`).
- The crash-dump trace format.
- The `xtc_stat_dump` snapshot format.
- The `xtcadmin` admin-socket protocol.

Each has a **format version byte** in its first byte and a
documented per-version layout.  The `xtcdump` tool reads every
format version we ever shipped, forever.  No flag day.

### 18.9 Documentation that cannot drift

- Reference manual generated by `dist/s_doc` from `PUBLIC:`
  comment blocks (BDB style).
- Every public function's doc comment carries an
  `XTC_AVAILABLE_SINCE: 1.x` tag.  `s_doc` builds a
  "what's new in 1.x" page automatically.
- ADRs (`docs/adr/`) capture every Q-decision (Q1-Q16 of
  (S)10 plus future ones).  Format: rationale, alternatives,
  consequences, status.  Immutable once accepted; superseded
  by a new ADR that links back.
- Every removal in stage 5 ((S)18.5) has its ADR updated to
  status `Superseded`.

### 18.10 Long-term support and the maintainer model

We commit (informally for now, formally once we hit 1.0) to:

- Each MAJOR has at least 18 months LTS past the next MAJOR.
- Security fixes are backported to all in-support releases.
- An `xtc-security@` list with a documented embargo policy.
- Coordinated disclosure with PG's security list when an issue
  affects threaded PG.

This is what makes a serious downstream consumer (say,
PostgreSQL itself) willing to depend on xtc.  Without it the
dependency is a liability.

### 18.11 Where this lives, milestone

```
dist/
|--- ratchets/
|   |--- globals.txt, coverage.json, p99.json, alloc.txt
|--- capabilities.in
|--- pubdef.in                    <- single source of API symbols
|--- s_abi, s_doc, s_migrate, ...
docs/
|--- adr/                         <- architecture decision records
|--- deprecation.md
|--- abi-stability.md
\--- compat-pthread.md
test/
|--- compat/                      <- frozen examples per release
\--- trace_compat/                <- span-shape diff tests
```

The machinery lands gradually, but the *commitments* are
made in **M0** (the README and `docs/abi-stability.md` ship
with the empty repo) so users know what they're buying into
before the first release.

---

## 19. Known gaps and roadmap

Things the design has identified but not fully specified.
Each has a target milestone; none blocks M0-M3.  This list
lives in the plan rather than the issue tracker because the
gaps are *architectural*: how we close them affects the
shape of the surrounding code.

### 19.1 Networking depth (M7 / M9 / M14)

(Status 2026-07: most of this section has SHIPPED -- TLS/mTLS,
SO_REUSEPORT, unix-socket credential passing, and DNS resolution are
all in the tree and CI; the notes below are kept for the design
rationale but are no longer a to-do list.)

- **TLS / mTLS** via configure-time-picked OpenSSL /
  BoringSSL / wolfSSL / SChannel / macOS Network framework.
  An `xtc_tls_t` over `xtc_io`.  M9.  DONE: src/io/tls_openssl.c
  (also LibreSSL), tls_gnutls.c, tls_mbedtls.c, tls_wolfssl.c,
  tls_schannel.c -- all in the tls-backends CI job.
- **DNS resolver.**  Sync `__os_getaddrinfo` (in the blocking
  pool) plus a cancellable async resolver (c-ares-shaped).
  M9.  DONE (sync): xtc_dns_resolve / getaddrinfo in io_net.c; the
  cancellable async c-ares-shaped resolver remains future work.
- **Connection pool** (`xtc_pool`) for backend-to-backend.
  M14.  DONE: src/inc/xtc_pool.h.
- **Unix domain sockets** with credential passing
  (`SO_PASSCRED`, `getpeereid`, Windows pipe equivalent).
  M7.  DONE (POSIX): SCM_CREDENTIALS / SO_PEERCRED / LOCAL_PEERCRED
  in io_net.c; Windows-pipe equivalent remains future work.
- **Accept scaling.**  `SO_REUSEPORT` accept distribution,
  BSD accept filters, Linux `SO_INCOMING_CPU` to pin
  accepted connections to the accepting reactor.  M7.  DONE
  (SO_REUSEPORT via xtc_tcp_opts_t.reuseport); accept filters +
  SO_INCOMING_CPU remain future work.
- **TCP knobs.**  `TCP_NODELAY`, `TCP_CORK`, keepalive,
  `TCP_USER_TIMEOUT`, congestion algorithm selection.
  Documented in `os_net.c`.

### 19.2 Cryptography building blocks (M14)

(Status 2026-07: the v1 core SHIPPED -- src/os/os_crypto.c has
SHA-256, HMAC-SHA256, AES-256-GCM, and an OpenSSL-backed CSPRNG,
reusing the OpenSSL TLS backend, NOSYS under other backends. The
remaining algorithms below shipped in v1.29.0 -- built ahead of a
concrete TDE/WAL-encryption consumer, each KAT-verified.)

`__os_crypto_*` shim over:

- AES-GCM (DONE), ChaCha20-Poly1305 (DONE v1.29.0; auth-encrypt for TDE).
- SHA-2 family (SHA-256 DONE), SHA-3 (DONE v1.29.0), BLAKE3 (DONE
  v1.29.0, portable reimpl -- OpenSSL/BoringSSL lack it; hashing for
  checksums and WAL).
- HMAC (HMAC-SHA256 DONE), HKDF (DONE v1.29.0, HKDF-SHA256).
- A `__os_csprng_t` per-loop CSPRNG seeded from `__os_rand_*` (DONE,
  OpenSSL-backed rather than the originally-sketched hand-rolled
  ChaCha20 stream).

Backed by libsodium / OpenSSL / BoringSSL / SChannel /
CommonCrypto.

### 19.3 Time virtualization for tests (M3)

A `xtc_clock_t` opaque object.  In production the singleton
`__xtc_real_clock` reads `__os_clock_mono`; in tests a
`xtc_test_clock` lets the test advance time deterministically
(`xtc_test_clock_advance(ns)`).  Every timer-using primitive
(timer wheel, deadlock-detector intervals, retry backoff,
stall detector) reads through the injected clock.  This
lands with M3 because every later milestone's tests benefit.

### 19.4 Fault injection framework (M5)

`xtc_fi_*`:

- Failure points named by `dist/s_fi` like `dist/s_async`
  parses calls.
- Per-test activation: "fail allocation N at site X with
  probability p".
- Latency injection: "delay every io_uring CQE by U(0, 100
  us)".
- Drop injection: "drop every Nth message on channel C".

Enabled by configure flag `--enable-fault-injection`; compiled
out of release builds by default.  Lands in M5 because the
multi-loop work is the first thing that *needs* it.

### 19.5 Sagas / multi-step coordination (M14) -- DONE (2026-07)

A small library on top of `xtc_future`:

```c
xtc_saga_t s; xtc_saga_init(&s);
xtc_saga_step(&s, do_step1, compensate_step1, ctx);
xtc_saga_step(&s, do_step2, compensate_step2, ctx);
xtc_saga_step(&s, do_step3, compensate_step3, ctx);
int rc = await(xtc_saga_run(&s));   /* runs forward; on failure, runs compensations in reverse */
```

Not strictly needed for v1; right abstraction for replication
coordination, distributed transactions, complex extension flows.
M14.

### 19.5a Whole-library security/CVE audit (pre-1.21.0) -- DONE

Source audit of src/ prioritizing network-facing parse paths, then the
send-path / allocator size arithmetic / Windows-IOCP-SChannel / signal
paths.  Headline: NO remote CVE-class bug -- the framed transport
bounds its claimed length, the SChannel decrypt consume-underflow is
already guarded, TLS record parsing is delegated to the TLS library.
Two defense-in-depth fixes landed (commit 3f325a6): F1 an int-cast
truncation in xtc_net_recv/send_frame's I/O loops (a >2 GiB span
overflowed the (int) cast; reachable only on the library-internal
subprocess control channels), clamped to a 1 GiB per-syscall chunk;
F2 a config-overflow in tnt arena_init (slot_count*stride from Isolate
type registration could wrap size_t), guarded.  Also fixed the rcu.c
lazy-slab-init data race (commit e7908e9) found by the cskip TSan
stress.  Full artifact + reviewed-and-sound list:
.agent/SECURITY_AUDIT_2026-07.md.  Verified: security-sweep gate,
ASan+UBSan on the network + new-code tests, 53-test DST suite, -Werror.

### 19.5b Cross-thread wake path contention (proc.c __lt_lock) -- DONE (correct, but NOT the PG bottleneck; see 19.5c)

The cross-thread `xtc_proc_wake()` / main-thread `xtc_send()` path resolved
the target through a single process-global `__lt_lock` (Strategy 2 in
`__resolve`), a real global serial section for topologies that fan wakes
across execs.  FIXED: the loop registry `__lt[]` slots are now atomic
(`_Atomic loop`/`tbl`); `__resolve`'s Strategy-2 scan and `__table_for`'s
existing-table lookup are LOCK-FREE (acquire loads).  Only loop
create/destroy take the lock, publishing via release stores.  Verified:
full DST 52/52, test_proc_wake_crossthread 0/100 lost wakes x20, TSan-clean
(clang+fibers).  See .agent/WAKE_PATH_CONTENTION_2026-07.md.

IMPORTANT CORRECTION: the PG fiber-carrier team's follow-up MEASUREMENT
FALSIFIED this as their bottleneck.  Uprobe under load: xtc_proc_wake =
0-1 calls/10s, xtc_proc_wait_fd = 39/10s -- the carrier cycles resumable
backends in USERSPACE, so the wake/park path (hence __lt_lock) is off
their hot path entirely.  This fix stays (it is correct and removes a
genuine global serial section for cross-exec fan-out), but it does NOT
move the fiber-per-session PG plateau.  The real bottleneck is 19.5c.

### 19.5c Per-loop proc-table lock (t->lock) on the common send cycle -- DONE (striped, option B; waker race tracked separately)

DONE 2026-07 (commit 39afc9d): replaced the single per-loop t->lock
with 16 stripe mutexes keyed by local_id (same scheme as xtc_chash), so
sends to procs with different local_ids no longer serialize; grow +
whole-table scans claim all stripes ascending.  Chose striping
(option B) over the full lock-free-reader RCU rework (option A) per
.agent/PROC_TABLE_LOCK_2026-07.md.  Also fixed a pre-existing DCL race
in __proc_slabs_ensure.  New test_proc_table_stress (16000 concurrent
sends, exact conservation, ASan-clean); DST replay-identical, messaging
tests TSan-clean, gcc -Werror clean.  FOLLOW-UP: the stress surfaced a
separate pre-existing benign waker register/wake race
(.agent/WAKER_RACE_2026-07.md), fix by making xtc_waker_t.{loop,task}
_Atomic in its own session.  Original analysis below.

### 19.5c-orig Per-loop proc-table lock (t->lock) -- root-cause analysis

Root-caused from the PG team's verified evidence (heap-allocated
pthread_mutex, ~367k __lll_lock_wait_private/10s, on the common
cooperative cycle with zero wake/park syscalls, flat in carrier count,
absent at -c1): the contended lock is `t->lock`, the per-LOOP
`xtc_proc_table` mutex (proc.c ~570), shared by EVERY fiber/proc on a
carrier.  Every `xtc_send` -- including a same-loop fiber-to-fiber
hand-off -- calls `__resolve` -> `__table_lookup` (proc.c ~649), which
takes `t->lock` to read the slot and pin the target with a refcount.  In
a fiber-per-session server the per-command reader->backend->reply
hand-off is one-or-more such sends, so every fiber on a carrier
serializes on that one per-loop lock; throughput is bounded by
per-carrier-lock throughput => flat in carrier count.  See
/tmp/libxtc-proc-mutex-contention-reply.md (reply to the team) and
.agent/WAKE_PATH_CONTENTION_2026-07.md.

Fix (its own session, NOT this release): make `__table_lookup`'s READ
lock-free (RCU/seqlock) against the existing teardown protocol -- the
slot detach + owner-ref-drop happen under this same lock precisely so a
resolver sees live-and-pins-or-NULL, never a freed pointer; the lock-free
version must preserve that (pin-then-recheck-under-RCU, the same
discipline xtc_rcu/xtc_chash already use here) or it reintroduces a
use-after-free on proc exit.  MUST land with a DST test: a seeded
resume-vs-exit race that stays UAF-clean and replay-identical.  Secondary:
the per-proc `mbox_lock` on the same-loop mailbox hand-off (lighter, do
after the t->lock A/B confirms the ceiling moves).  Ship the release
build with -g3 -fno-omit-frame-pointer so the team can resolve
__lll_lock_wait_private to __table_lookup themselves.

### 19.6 Priority inheritance through the lock manager (M13c) -- RE-SCOPED (2026-07): the feature AS WRITTEN is premature; there is NO priority substrate to inherit into.

Investigated directly (2026-07) after three failed subagent attempts.
The root cause of those failures is now clear and is NOT an execution
problem: **the scheduler and proc layer have NO priority concept at
all** (grep confirms zero priority/prio fields in src/evt/*, proc.c,
xtc_proc.h, xtc_loop.h, xtc_exec.h; the run queue is plain FIFO +
work-stealing).  Classic priority inheritance exists to prevent
PRIORITY INVERSION -- a high-priority task blocked on a lock held by a
low-priority task that the scheduler won't run.  With no priority
scheduler there is no inversion to prevent, so "the holder inherits the
requester's priority" has nothing to inherit INTO and nothing to act on.
The prior notes framed this as "small side-table + tie-breaker logic,"
but a tie-breaker is meaningless without a scheduler that breaks ties by
priority.  The three subagents were asked to build on a substrate that
does not exist.

TWO honest paths (pick when a real consumer needs it -- measure-first):

  (a) LOCK-MANAGER-LOCAL priority (the useful, self-contained piece,
      and what BDB's lock manager actually has): an OPTIONAL per-locker
      priority integer (new xtc_locker_set_priority, ABI-additive,
      mirroring the existing xtc_lockmgr_id_set_timeout attribute
      setter -- NOT a scheduler priority).  Use it for (1) WAIT-QUEUE
      ORDERING: when the lock frees, grant the highest-priority
      compatible waiter first instead of strict FIFO; (2) DEADLOCK
      VICTIM SELECTION: prefer to abort the lowest-priority locker in a
      cycle (the detector already walks the wait-for graph; this is a
      comparison change in victim choice).  Fully contained to
      lock_mgr.c + one new public setter.  This is real value and
      implementable today; it is NOT "priority inheritance" (no
      transitive priority donation), it is priority-ordered granting +
      victim selection.  Deliver this if a consumer asks for fairer
      grant ordering under contention.

  (b) TRUE priority inheritance -- requires FIRST building a
      priority-aware scheduler (per-proc priority field + a run queue
      that honors it + preemption/reordering when a higher-priority
      proc becomes runnable), THEN donating a blocked high-priority
      waiter's priority to the holder proc for the hold duration.  This
      is a large, cross-layer feature (scheduler + proc + lock mgr),
      NOT a lock_mgr.c-only change, and should be its own milestone
      with its own DST proof (plant a priority-inversion, prove the
      donation resolves it deterministically).  Do NOT attempt as a
      bolt-on.

DECISION: neither is started; both are correctly deferred-until-needed.
The PLAN entry previously implied (b) was a small wiring task -- it is
not.  If asked to "do 19.6," clarify which: (a) is a focused session,
(b) is a milestone.  Lead implements whichever directly (not a
subagent -- the substrate confusion is exactly what tripped three
attempts).

### 19.7 Backpressure protocol (M9)

Beyond bounded channels:

- High/low watermarks on every bounded queue.
- Reactive-streams `request(n)` credit protocol on
  `xtc_chan_*`.
- Admission control at the connection-accept layer:
  `xtc_admission_t` that the listener consults; rejects with a
  documented error code and a Retry-After-style hint.
- Per-class CPU shares for the data plane vs admin plane.

### 19.15 Container / cgroup awareness (M0) -- DONE (2026-07, cgroup v2)

`__os_ncpus()` reads cgroup v2 `cpu.max` first, falling back to
`/proc/cpuinfo`.  `__os_mem_max()` reads `memory.max`.  OOM
cooperativity reads `memory.events`.  Default reactor count and
default per-proc memory cap are computed from these.  Without
this, defaults are wrong on every Kubernetes deployment.  Ships
in **M0** because it affects every test run on CI containers.

### 19.16 Internationalization (M14)

ICU collation through L0; `gettext` for error messages
(extracted from `XTC_E_*` tables); IANA `tzdata` access via
`__os_tz_*`.  M14.

### 19.17 Sandboxing and security (M14)

seccomp profile generator (auto-derived from the syscalls our
`os_*.c` actually issues, plus a per-extension delta).
Landlock on Linux, pledge/unveil on OpenBSD, AppArmor/SELinux
context support, capability dropping helpers.  Address-sanitization
at process boundary (CFI, shadow stacks, Intel CET) where the
toolchain supports it.  M14.

### 19.18 Hash tables and other concurrent data structures (M13a/b) -- xtc_chash DONE (all tiers); xtc_cskip DONE (all tiers); bloom/HLL DONE (xtc_prob, v1.29.0)

- RCU-protected concurrent hash table (`xtc_chash`) --
  primary RCU consumer.  M13a.  DONE: unit + DST
  (test_sim_chash: RCU-reclamation UAF-safety, replay-identical) +
  PBT (model equivalence) + bench.  No longer provisional.
- Concurrent ordered map / skiplist (`xtc_cskip`).  M13b.  DONE:
  a Pugh skiplist on xtc_rcu, lock-free readers + single writer
  mutex (v1; fine-grained writer locking deferred), min/floor
  ordered queries.  Reviewed against the mature lock-free
  reference at ~/ws/skiplist (Fraser/Harris + EBR + splay); the
  single-writer design deliberately avoids marked-pointer
  help-unlink since writers are mutually exclusive.  Full tiers:
  unit (incl. concurrent + TSan), DST (test_sim_cskip:
  UAF-safety + ordered-query consistency, replay-identical), PBT,
  bench, man page.  Its concurrent stress surfaced a PRE-EXISTING
  RCU double-checked-locking race (__rcu_slabs_ensure), now fixed
  (both slab pointers _Atomic, acquire/release).
- Bloom filter, HyperLogLog (small library; mostly numerical).
  M14.  DONE (v1.29.0): xtc_prob module (src/ptc/prob.c,
  src/inc/xtc_prob.h).  xtc_bloom_* (Kirsch-Mitzenmacher double-hashing,
  sized from a target false-positive rate) + xtc_hll_* (bias-corrected
  estimator with small-range linear counting + large-range 2^32
  correction, plus merge).  Single-threaded, no -lm dependency
  (hand-rolled ln).  KAT/statistically tested; man xtc_prob(3).

### 19.19 Compositional property tests (M11) -- DONE (2026-07, as a DST sim test)

DONE (commit b2bcba2): test/sim/test_sim_composition.c draws a seeded
random SCRIPT of mixed process-lifecycle ops (spawn, spawn_monitor,
spawn_link, send, monitor-existing, exit) across 4 loops under the
pessimal scheduler and asserts the SYSTEM-WIDE invariants no
per-primitive test covers: INV1 every monitor fires exactly once
(monitors==DOWNs, NOPROC counts as fired), INV2 every link fires
(links==EXITs), INV3 no orphans/leak (xtc_inspect_procs shows 0 live
procs after quiescence), INV4 byte-identical replay + a different seed
reorders but holds every invariant.  Implemented as a DST sim test
rather than test/hegel/composition/ because process lifecycle needs
the real executor + seeded deterministic scheduler (which hegel does
not provide) and DST additionally gives replay-identity.  Verified
ASan-clean, warning-free, green in the 54-test DST suite.

### 19.20 Graceful shutdown protocol (M9)

Documented multi-stage drain orchestrated by `xtc_app_shutdown`:

1. Stop accepting new connections.
2. Send `'$xtc_shutdown'` to every `xtc_proc`.
3. Wait for `drain_deadline_ms` (default 30 s) for procs to
   exit.
4. Force-cancel via `xtc_abort_source` with `force_deadline_ms`
   (default 5 s).
5. Force-kill any survivors; supervisor logs them.
6. Flush WAL, close fds, exit.

Responds correctly to SIGTERM (graceful), SIGINT (graceful with
shorter deadline), SIGQUIT (immediate).  M9.

### 19.21 Power / kernel-tuning advisor (M14) -- DONE (2026-07)

`xtc_app_start` runs a battery of cheap probes:

- `cpufreq` set to `performance`?
- `intel_pstate=disable`?
- `transparent_hugepage=madvise`?
- `vm.swappiness` low?
- `kernel.sched_autogroup_enabled` off (for latency)?
- io_uring not blocked by seccomp?

Each "off" emits a NOTICE with a recommendation.  Operators
don't want to hunt through tuning guides to learn their kernel
is fighting them.  M14.

### 19.22 IOCP-vs-readiness worked example (M6) -- DONE (2026-07, docs/io-models.md)

A documented translation table in `docs/io-models.md` showing
the same `xtc_io_op` pattern under epoll, io_uring, kqueue, and
IOCP, side by side, with a worked example per backend.  Lands
with M6 (the milestone that adds the non-Linux backends).

### 19.23 The `XTC_NOALLOC` discipline (M14) -- DONE (2026-07, dist/s_noalloc)

Annotation on files where the hot path runs.  `dist/s_noalloc`
lint forbids any allocation symbol reference (malloc, palloc,
xtc_palloc, slab alloc) inside such files.  Files initially
annotated: `evt_loop.c`, `evt_deque.c`, `evt_timer.c`,
`io_uring.c`, `lock/lr.c`, `lock/lw.c`'s fast paths.

### 19.24 macOS/Apple Silicon parity (from a 2026-07-13 external review)

Correctness on macOS/arm64 is not in question (full suite, DST, and a
1M-fiber run all pass there).  These are performance/developer-
experience gaps, tracked, not started (details in
`.agent/ROADMAP_2026-07.md` and `.agent/AFD_ASYNC_COMPLETION_2026-07.md`
for the related Windows work):

- **Mach-O arm64 fcontext substrate.**  `fctx_aarch64_aapcs.S` is
  ELF-only; Apple Silicon always falls back to the ucontext substrate,
  which pays a `sigprocmask` syscall per fiber switch (~31 us/switch
  measured on an M3 Pro, vs low tens of ns for fcontext on Linux). Add
  a Mach-O AAPCS64 variant (boost.context ships a working reference)
  and make it the default substrate on Apple arm64, or at minimum let
  `XTC_CORO_FORCE_FCTX` build+link on macOS so it can be CI'd.
- **A macOS timer source for involuntary preemption.**  `xtc_preempt`
  Phase 2 needs a per-thread CPU-time signal; macOS has neither
  `timer_create`/`CLOCK_THREAD_CPUTIME_ID` nor a usable per-thread
  `setitimer`.  Investigate a GCD dispatch timer source or a per-worker
  kqueue `EVFILT_TIMER` to drive the tick.  Until this lands, `xtc_preempt`
  correctly and honestly degrades to cooperative-only on macOS (now
  documented in KNOWN_ISSUES.md and `xtc_preempt.3`).
- **Split `src/ptc/proc.c` by concern.**  ~100 KB / 50 public functions;
  builds and tests clean but is a maintenance/review hotspot.  Split
  mailbox/envelope, links-and-monitors, and spawn/lifecycle into
  separate translation units under the same public header, no behavior
  change; re-run the full suite (unit + DST + sanitizers) before/after
  to prove nothing moved.

### 19.26 Reclaim completed fibers before loop teardown (from a 2026-09 external review)

**The limitation.**  A completed coro-backed task is NOT freed when it
finishes; it stays on `loop->all_tasks` until `xtc_loop_fini`, because
its `cleanup` hook is what releases the fiber stack + coro struct
(`src/evt/loop.c` DONE path; `src/evt/coro_uctx.c` sets
`t->cleanup = __coro_task_cleanup` at spawn).  Plain pinned tasks DO
recycle; coro-backed ones deliberately do not.

So for a long-lived service that spawns many short-lived procs, retained
memory tracks HISTORICAL work rather than concurrent work.  Measured at
1.49.2: 20,000 sequential procs with a maximum of ONE alive at a time,
64 KiB stacks -> VmSize +1,402,768 kB (~70 kB/proc), VmRSS +123,016 kB,
all of it released at `xtc_loop_fini`.  It is retention, not a leak, so
LeakSanitizer is silent on it -- which is exactly why it needs writing
down instead of trusting a green ASan run.

This is in tension with the "hold a bounded RSS on commodity hardware"
goal (S)0, so it is a real limitation and is documented as one in
docs/KNOWN_ISSUES.md, not implied away.

**Why it is deferred rather than fixed.**  Freeing at DONE instead of at
fini touches `loop.c`, `task.c`, all THREE coroutine substrates
(`coro_uctx.c`, `coro_fctx.c`, `coro_winfiber.c`) and `proc.c` in one
change, and it has to be correct against several things at once:

- a fiber cannot free its OWN stack while still running on it (the
  substrate frees it from the task cleanup, off that stack, by design);
- the `all_tasks` unlink is NOT thread-safe, and under work stealing a
  task can complete on a thief rather than its home loop;
- the loop steps a DONE coro once more to observe completion, and
  `__proc_free` must clear the coro's proc back-pointer or that step
  reads freed memory (this exact shape was a use-after-free caught by
  TSan in the 1.48.0 wrong-proc fix);
- outstanding cross-thread wakes may still name the task.

That is a cross-platform lifetime change in the least forgiving part of
the tree, and this area has a documented history of platform-asymmetric
regressions (a past fix looked fine once and hung 2-of-12 runs; another
was measured WORSE on FreeBSD than the baseline).  It is its own cycle
with its own A/B on both a readiness backend and a completion backend,
not a rider on a bug-fix release.

**Workarounds today**, in preference order: (1) let the loop finish and
`xtc_loop_fini` reclaim (correct for batch/phase-structured work);
(2) reuse long-lived worker procs that loop on `xtc_recv` instead of
spawning per unit of work -- this is also the faster path, since it
avoids per-spawn stack setup entirely; (3) for a service that must spawn
unboundedly, periodically drain to idle and cycle the loop.

**When it is done** it should come with a soak test that asserts RSS
stays flat across N spawn/exit generations on ONE long-lived loop -- the
check that would have caught this, and which no current tier makes.

### 19.25 DST maturity vs. FoundationDB/TigerBeetle + an optional GUI monitor

Full gap analysis in `.agent/DST_MATURITY_2026-07.md`.  Summary: the
core mechanism (mechanically-enforced determinism, a real fault
taxonomy, CI-gated swarms) is sound and arguably ahead of typical
practice, but BREADTH and TOOLING lag FDB/TigerBeetle's bar.  Tracked,
not started:

- **Backfill the planted-bug catalog** from 3 cases to one per asserted
  DST safety invariant (target 20-30).  Wire each into
  `scripts/dst-bug-inject.sh`.
- **Enforce buggify fault-space coverage as a release gate**: assert
  the swarm activates every named `XTC_SIM_BUGGIFY` site (14 today) at
  least once per run; fail the build if a site goes cold.
- **A failing-seed corpus** (`test/sim/corpus/`) that pins every seed a
  swarm/CI run ever caught as a permanent replayed regression case, so
  a fixed bug cannot silently regress.  DONE (`test/sim/corpus/seeds.txt`
  + `scripts/dst-corpus.sh`, in per-commit CI; 16 pinned rows).  Two
  lessons from populating it at 1.49.2, both now enforced rather than
  remembered: (a) the MECHANISM existing is not the same as the PRACTICE
  happening -- three seeds that a 100k sweep caught went unpinned until
  someone looked, so the swarm now PRINTS the paste-ready corpus row on
  failure and AGENTS.md carries "PIN EVERY FAILING SEED" as a DST
  yardstick; (b) a pin must be verified BOTH ways (it reproduces the
  named seed AND fails on the pre-fix build), because a row that passes
  without the fix is decoration, not a guard.  Note the swarm's reported
  seed is DERIVED (`0x9E3779B97F4A7C15 * (base+s+1)`) and is not an argv
  the test accepts, so the pinned value is the base OFFSET.
- **Seed minimization/shrinking** for a failing swarm run: delta-debug
  the schedule down to the smallest reproducer (fewest procs/messages/
  reorderings) instead of handing back only the raw seed.
- **Combinatorial fault-coverage reporting**: the swarm summary should
  report which fault COMBINATIONS (not just individual faults) were
  exercised per invariant class.
- **A public "bugs DST caught" ledger**: curate the DST-found entries
  already in KNOWN_ISSUES.md into one place framed explicitly as
  evidence, cross-linked from docs/testing.md.
- **Gate: fold the above into `make check-dst` (or a stricter variant)
  once it lands, with no future-regression exceptions** -- matches the
  "once we get there, hold the line" requirement.
- **Optional graphical DST monitor** (`tools/sim-monitor/`,
  TigerBeetle-VOPR-inspired): DEFERRED, LOW PRIORITY, not critical path
  (2026-07-13 -- built a real Phase-1 prototype in-session: an
  XTC_TAIL_SIM trace source, a recorder, and a raylib viewer
  redesigned as a Defender/Marco-Polo game -- ships=procs, colored
  balls=in-flight messages, a red "Marco" hunter=a buggify activation
  the runtime dodges by retrying.  The trace-recording/parsing data
  path was proven correct end-to-end; the on-screen rendering could
  not be visually verified in that session's sandbox for reasons
  unrelated to the code (Wayland/EGL vs X11/GLX GLFW backend
  selection, then a chain of screenshot-tooling/protocol/permission
  failures) and the user tabled it as non-critical.  Reverted cleanly
  from main; see .agent/GUI_VIEWER_PARKED_2026-07.md for the full
  postmortem, the environment gotchas to avoid next time, and where to
  find the reverted source if picked back up).  If revisited: same
  shape as before -- own directory, never wired into `make check`,
  `libxtc.a`, or the default build/meson target, portable macOS+Linux.
  Phase 1: live/recorded "watch it run" viewer.  Phase 2 (harder):
  scrubbable replay stepping a deterministic seed run backward/
  forward, VOPR-style.  Never claimed as a correctness mechanism --
  the sim + its assertions remain that; the viewer is a debugging aid
  layered on top.

---

### 19.27 Production-readiness review, 2026-09-23 -- the gap list

An in-depth review of every public API, the examples, the tests and the
documentation against the question "is this production grade, and does it
do what it says?"  Method: read the code, then for every candidate finding
either REPRODUCE it (a probe or fuzzer, output recorded), SOURCE-VERIFY it
(exact lines, unambiguous), or mark it SUSPECTED.  Findings taken from a
subagent were re-run by the reviewer before being listed; nothing here is
on report alone.  Reproducers live under /tmp/apiaudit_b, /tmp/secaudit,
/tmp/exaudit (not shipped; the tasks below say how to recreate each).

THE VERDICT, stated plainly: the runtime core (loop / task / proc / io /
lock manager / allocator) is in good shape and its public-API test reach is
excellent -- 632 PUBLIC functions, only 6 with zero test references; 238
allocation sites and 0 discard the rc; the RESP, Quack and cfg parsers
fuzz clean under ASan+UBSan; the frozen lock-layer ABI is byte-identical to
v1.0.0.  What is NOT production grade is at the edges, and it clusters into
five themes: (1) contracts the docs promise and the code does not keep,
(2) a marketing layer (README) ahead of the implementation, (3) TLS
hostname verification missing on two backends with no test that would
notice, (4) process-spawn and supervisor lifetimes that overlap or
use-after-free, and (5) a flagship example that nothing gates.  Each is a
task below, ranked.  P0 = must fix before calling any release "production";
P1 = before the next minor; P2 = hygiene.

STATUS (2026-09-24, the 1.50 campaign): each item is tagged [DONE <commit>]
where fixed.  The campaign also found and fixed defects the review did not
list: xtc_sup_join freed a running supervisor (f6637ef); loop_fini leaked
park timers once a timer slab existed (42fe0e2); SIGPIPE killed the host on
every TLS backend and in xtc_net (5653513, 2711c82); a short-lived xproc
child's status was always 96 (0f007ca).  It REPRODUCED and fixed five lock-manager
defects on the 1.49.5 baseline, two of them mutual-exclusion violations
(same-locker conversions granted past other holders and weakened a held
mode; enum-order downgrade; conversion queued behind its own waiter;
upgrade ignoring the deadline and leaving the old entry) -- 87219d3, with a
new DST mutual-exclusion oracle and a pinned seed.  Not DONE
below means not yet done.

#### P0 -- correctness and safety

- [DONE c1841bc] **19.27.1  xtc_xproc_destroy is a use-after-free when a monitor shadow
  is live.**  REPRODUCED under ASan: destroy while the child runs frees
  p->os (osproc.c:430 via xproc.c:356); the shadow_proc spawned by
  xtc_xmonitor is parked in xtc_osproc_wait and reads the freed struct
  when the child later exits (osproc.c:322).  A non-ASan run prints
  "got DOWN after destroy" and looks fine, which is why it shipped.  The
  inline comment at xproc.c:356 ("signals + reaps if running") is false
  on both counts.  TASK: refcount p->os (shadow holds a ref) or make
  destroy cancel-and-join the shadow before freeing; add the ASan probe
  (/tmp/secaudit/xproc_uaf.c) as test/m10/test_xproc destroy_while_live.

- [DONE c1841bc] **19.27.2  xtc_xproc_destroy neither signals nor reaps a running child.**
  REPRODUCED: after destroy, kill(pid,0)==0 and waitpid(WNOHANG)==0 --
  the OS child is orphaned and becomes a zombie later.  xtc_xproc(3):126
  promises it "signals and reaps the child if still running".  TASK: a
  bounded terminate-and-wait (SIGTERM, deadline, SIGKILL, reap), or rename
  the contract and add xtc_xproc_terminate(timeout).  Same probe.

- [DONE 0f007ca (+ a second bug: short-lived child status was 96)] **19.27.3  xtc_xproc DOWN collapses a signal death into an EXIT.**
  REPRODUCED: child does *(int*)0=0 -> DOWN kind=1 (EXIT) signal=0
  exit_code=11.  A supervisor cannot tell "crashed with SIGSEGV" from
  "called exit(11)".  Mechanism: xproc.c ~252-276 maps WTERMSIG to a
  positive reason and calls xtc_exit_self, which proc.c tags as EXIT.
  TASK: an internal typed-exit path that preserves kind=SIGNAL (and a
  real NOCONNECTION kind for control-channel loss).  Test: child exits 0
  / 1 / 11; child receives SIGSEGV; connection lost with child alive.

- [DONE 8680179] **19.27.4  xtc_sup ONE_FOR_ALL / REST_FOR_ONE restarts OVERLAP the old
  children's cleanup.**  REPRODUCED 3/3: a shared-resource hold count
  reached 4 where steady state is 2 -- a replacement child ran while its
  killed predecessor still held the resource.  sup.c ~254-298 is
  fire-and-forget xtc_exit_pid + mark dead + respawn.  For children that
  share a C resource this is a double-holder bug, not latency.  TASK:
  stop -> wait cleanup-complete (proc-table absence, exactly as
  xtc_arena_group_discard already does) -> respawn, with a bounded
  escalation when an old child will not finish.  Test: hold an old
  child's cleanup gate closed and assert no replacement touches its
  resource; release and assert restart order + intensity.

- [DONE 340574c] **19.27.5  xtc_lock_vec is documented atomic-all-or-none on the FROZEN
  lock ABI, and is not.**  REPRODUCED: two GETs, second would block ->
  rc=XTC_E_AGAIN, executed=1, and the first lock is STILL HELD.
  man/man3/xtc_lockmgr.3:92-93 and :161-165 say "succeed-or-rollback ...
  no partial state is left"; the HEADER (xtc_lockmgr.h:213-217) says the
  opposite.  A "compound acquire" that leaves partial state is a deadlock
  generator for its consumer.  TASK: implement rollback (release the
  executed prefix on any non-OK op) -- the right answer for a lock
  manager -- and fix the man page to match whichever contract ships.
  The layout is frozen; the BEHAVIOR is what is wrong.  Test: the
  /tmp/apiaudit_b/p_vec probe as a munit case.

- [DONE cdc3dab] **19.27.6  TLS hostname verification is a no-op on GnuTLS and wolfSSL.**
  SOURCE-VERIFIED: tls_gnutls.c:424 and tls_wolfssl.c:393
  xtc_tls_set_hostname return XTC_E_NOSYS.  A client on those backends
  verifies the CHAIN but not the NAME: any valid certificate for any host
  is accepted.  The header does say "XTC_E_NOSYS on a backend that
  cannot set it", but README lists both as "pass the m18 suite in CI",
  which reads as parity.  TASK: implement (gnutls_server_name_set +
  gnutls_x509_crt_check_hostname in the verify callback;
  wolfSSL_check_domain_name); until then the README TLS matrix MUST say
  which backends verify hostnames.

- [DONE cdc3dab] **19.27.7  No test on ANY backend asserts a wrong-hostname certificate is
  REJECTED.**  REPRODUCED: grep test/m18 for wrong/mismatch/bad hostname
  = 0.  The only set_hostname test checks SNI *selection*, and it SKIPS
  on NOSYS (test_tls_server.c:963-970), which is exactly how 19.27.6
  stayed hidden while "passing m18 on every backend".  TASK: generate a
  cert for CN=a.example, connect expecting b.example, assert the
  handshake FAILS -- on every backend; make the SNI/hostname cases FAIL
  rather than SKIP where a backend lacks the capability, or publish a
  per-backend capability matrix the test asserts against.

- [DONE 517f9d5, 442e120 (SChannel still open)] **19.27.8  A zeroed xtc_tls_opts_t is verify-NONE for a CLIENT.**
  SOURCE-VERIFIED: verify_peer=0 + verify_peer_mode=DEFAULT resolves to
  XTC_TLS_VERIFY_NONE (tls_openssl.c:557-560), so `opts = {0}` on the
  client role does no certificate verification, silently.
  Insecure-by-default.  TASK: default the CLIENT role to REQUIRE unless
  explicitly set NONE (a minor-version behavior change -- document it),
  or at minimum log once at ctx_create when a client verifies nothing.

- [DONE b031dfb] **19.27.9  POSIX xtc_xspawn_entry forks WITHOUT exec and stands up a
  full libxtc runtime in the child of a multithreaded parent.**
  SOURCE-VERIFIED: xproc.c:311 oo.fn=child_fn -> xtc_xproc_child_main
  (xproc.c:183) -> xtc_loop_init / xtc_proc_spawn / xtc_loop_run, i.e.
  malloc + mutex init + ring setup after fork() with N executor threads
  in the parent.  Only async-signal-safe calls are permitted there;
  malloc can deadlock on a lock another parent thread held at fork.  The
  exec path also does snprintf+setenv post-fork (osproc.c:247-250; setenv
  is not async-signal-safe).  TASK: make the named-entry path re-exec on
  POSIX (as Windows already does) and resolve the entry in the fresh
  image; build the XTC_CTRL_FD env BEFORE fork and pass via execve.  Test:
  spawn from a parent whose other threads hammer malloc/locks, in a loop.

#### P1 -- contracts and claims

- [DONE 0168e16, e66ceb2, c2d6110] **19.27.10  The documented 6-stage graceful shutdown does not exist.**
  SOURCE-VERIFIED: PLAN 19.20 describes xtc_app_shutdown with
  drain_deadline / force_deadline / '$xtc_shutdown' broadcast and
  SIGTERM/SIGINT/SIGQUIT handling; grep src/ for any of it = 0.
  xtc_app_stop is a one-line call to xtc_sup_stop.  The LIBRARY installs
  no signal handling; only examples/05_rexis/main.c does, on its own.
  For a runtime marketed for long-lived services this is a real gap.
  TASK: either implement the drain protocol (stop accept -> broadcast ->
  bounded drain -> force-cancel -> report survivors) with a signal-safe
  trigger, or mark 19.20 NOT IMPLEMENTED and remove the claim from the
  README's fault-tolerance pitch.  Ship an example that drains on SIGTERM
  (see 19.27.17).

- [DONE 0bb8b64 (inbound accept fds not meterable: no xtc_net_accept)] **19.27.11  xtc_res caps bound almost nothing.**  SOURCE-VERIFIED:
  production acquire sites -- MEM_BYTES: 1 (slab chunk alloc only),
  TASKS: 1, FDS: 0; the mctx allocator charges nothing; xtc_net charges
  nothing.  README ("hold bounded RSS, file descriptors, in-flight tasks
  ... Backpressure is built in") and xtc_res.h:12-16 promise otherwise;
  xtc_runtime.h:80-86 admits accounting is opt-in.  A consumer setting a
  MEM_BYTES cap bounds slab chunks and nothing else.  TASK: either charge
  mctx and xtc_net/accept against the caps (the honest fix), or rewrite
  the README/xtc_res.h to say exactly what is metered.  Add a test that
  sets a cap and asserts the SECOND kind of allocation is refused.

- [DONE 35a1331] **19.27.12  xtc_reg_register_mon returns XTC_OK when enrollment was
  lost.**  REPRODUCED: 3 monitored registrations, all rc=0; after all
  three workers exit, 2 stale names remain (whereis w1=0 w2=0).
  v1.49.3 made the drop DIAGNOSABLE (XTC_TAIL_LIFECYCLE_DROP); the API
  still promises coverage it did not establish.  TASK: fail / roll back
  the registration when the enrollment send fails, or reserve control
  capacity so it cannot fail.  Test: saturate the reaper mailbox, then
  register_mon, then exit the pid; assert either failure or reap.

- [DONE 7c54762 70484c7 292b86a b2c7562 d66fa5e b2393cc f62c932; gates f0c16ff.  NOTE: the session_source==99 and "wrong generated extern list" claims were WRONG (probe read the value before the call; s_include never scans headers)] **19.27.13  Contract inconsistencies found by probe, batch.**  All
  REPRODUCED:
    - xtc_exit_pid_deadline(unknown pid) -> XTC_OK + DELIVERED, while
      xtc_exit_pid(unknown pid) -> XTC_E_INVAL and the SAME header says
      INVAL for an unknown pid (~xtc_proc.h:217) a few lines above the
      note that says DELIVERED.  Pick one (INVAL is the honest one).
    - xtc_cfg out-of-range: global set -> XTC_E_RANGE (-4), session set
      -> XTC_E_INVAL (-1), man page says INVAL.  One condition, two codes.
    - xtc_cfg_register duplicate -> -1; man page cites XTC_E_EXIST, which
      does not exist in xtc.h.  xtc_cfg_session_source(unset) -> 99; doc
      says DEFAULT=0.
    - PUBLIC: marker at xtc_cfg.h:257 declares `int xtc_cfg_session_bind`
      but the prototype and impl return xtc_cfg_session_t* -- the
      generated extern list is wrong for this symbol.
    - xtc_cfg_get_string returns an internal pointer with no documented
      lifetime, and xtc_cfg_set_string frees the old one: a reader that
      copies after the lock drops can read freed memory under a
      concurrent set.  Document "valid until next set" AND add a copying
      getter.
    - xtc_proc_wait_fd(closed fd) -> XTC_E_AGAIN+TIMEOUT on io_uring: a
      programming error presents as a timeout.
    - xtc_res_set_alert accepts pct=0 and 1.0 (doc: open interval);
      xtc_res_set_cap(-5) makes the kind unbounded, undocumented;
      xtc_sleep_ns(-5) -> -1 undocumented.
    - xtc_slab redzone violations fprintf to stderr unconditionally from
      a library; route through xtc_log or a callback.
  TASK: one commit per bullet, each with the probe line as its test.

- **19.27.14  README status is stale in BOTH directions.**  "L5 PG
  adapter: Designed; not yet implemented" -- src/orc/pg.c exists (92
  lines, 4 PUBLIC fns, tested).  Example table lists 11; `make
  check-examples` gates 5 (01-04, 10).  README:17 says 04's "detector
  aborts the youngest"; the example's own header says the victim is a
  RANDOM shuffled deck -- the README misdescribes the example's central
  point.  TASK: a doc pass keyed to `git grep` evidence, and extend
  test/m0/test_docs_abi.sh's "cited path must exist" idea to the README
  example table (every listed example must be a make target that CI
  runs, or be labelled "not gated").

- **19.27.15  6 public functions have zero references anywhere in test/,
  examples/ or snippets.**  REPRODUCED: xtc_cfg_ref_get_int64,
  xtc_cfg_ssn_set_bool, _set_double, _set_enum, _set_int64,
  xtc_xproc_child_main.  TASK: a test each; make the man-coverage gate
  (test/m0/test_man_coverage.sh) also require >= 1 test reference per
  PUBLIC symbol so this cannot regress.

#### P1 -- examples (the consumer's first contact)

- **19.27.16  05_rexis, the README "flagship", is in neither make check
  nor CI.**  SOURCE-VERIFIED: 0 references in dist/Makefile.in and
  ci.yml.  Its budget tests (test/m99/test_rexis_budgets.c: memory / key
  / connection / iops / cores, forking the real server) sit behind a
  standalone Makefile nothing invokes.  README:159-161's "stays inside
  hard caps under load" is backed by a test nobody runs -- and that
  test's iops assert (:344, success_count >= 100) passes whether or not
  the limiter works.  TASK: wire test/m99 into check-examples and the CI
  examples job; make the iops assert bite (observed rate <= limit *
  slack); assert the memory cap by measuring, not by exit code.

- [PARTLY DONE ed69ccc (graceful-drain snippet)] **19.27.17  Missing examples.**  No single-file TCP echo server on
  xtc_net + xtc_proc_wait_fd (the most common first real program -- 08 is
  the Isolate layer, 09 is three files); no TLS client/server pair; no
  graceful-drain-on-SIGTERM (blocked on 19.27.10).  TASK: add all three
  as gated snippets under docs/_includes/snippets/ so they are release
  gates, not decoration.

- **19.27.18  Teaching-quality defects in the gated examples.**
  SOURCE-VERIFIED: 01_hello_async.c has zero teardown (no
  xtc_loop_fini) -- the first file a newcomer copies teaches "never
  destroy the loop".  03:115 xtc_scope_close and :203
  xtc_loop_set_stall_budget rc unchecked.  04:239-268 `(void)xtc_lock_get`
  on the FIRST lock of both txns -- if it fails the "deadlock" demo
  silently runs a fake scenario; :306 pthread_create rc unchecked.
  08_tnt/echo.c parses argv with bare atoi (:232-237): `tnt_echo --help`
  becomes port 7777 and BLOCKS FOREVER (REPRODUCED -- it stalled this
  review for 50 minutes); every other server example has getopt+usage.
  TASK: fix each; add a lint to check-examples that every example binary
  exits 0 on --help within 2s.

#### P2 -- test-strategy hygiene

- **19.27.19  Allocation-failure paths are essentially untested.**
  REPRODUCED: 15 XTC_INJECT sites in all of src/ (io_common 8, proc 2,
  lock_lr 2, svr 2, lock_lw 1), ZERO in src/os/os_alloc.c, ZERO tests
  install a failing allocator hook -- against 238 __os_*alloc calls.
  Error-code asserts are healthy (952 vs 1752 XTC_OK asserts), so the
  hole is specifically OOM, not error paths generally.  TASK: an
  OOM-injecting allocator hook in one munit fixture that fails the Nth
  allocation, swept over every create/destroy pair; every leak or crash
  it finds is a real bug (the API-discipline rule already guarantees
  the rc is checked, so this tests the CLEANUP after the check).

- **19.27.20  No soak test asserts a memory bound.**  REPRODUCED: 5 test
  files touch RSS/rusage, ZERO assert an RSS ceiling under sustained
  spawn/exit churn.  Given the documented fiber retention (19.26), the
  one test that would catch a memory-growth regression does not exist.
  TASK: the soak described in 19.26 -- N generations on ONE long-lived
  loop, RSS must plateau -- as a nightly job first (it will FAIL today,
  by design), promoted to gating when 19.26 lands.

- **19.27.21  Vacuous-pass surface is uninventoried.**  REPRODUCED: 47
  `return MUNIT_SKIP` + 27 shell `exit 77` + 50 hardcoded sleep()s in
  test/.  Hot spots: test_proc.c (9 skips), test_tls_server.c (9 -- see
  19.27.7), test_accel.c (4), test_xproc.c (4).  Not every skip is
  wrong; none is inventoried, so a suite that passes vacuously on a
  platform is indistinguishable from one that passes.  TASK: make `make
  check` print a per-suite SKIP count and the reason string at the end
  (the PBT tier already does this loudly -- copy it), and turn each
  timing sleep into an event wait or a bounded retry.

- [DONE dc9b7e8] **19.27.22  Shipped sim tests hardcode a host path.**  SOURCE-VERIFIED:
  /scratch/xtc-test in test/sim/test_sim_aiov.c:118,
  test_sim_buggify4.c:210, run_sim_tests.sh:28.  TASK: honor TMPDIR like
  the swarm now does; a hardcoded first-choice path is a portability
  smell in a suite that claims determinism "on any machine".

- [DONE a019824] **19.27.23  Quack JSON integers saturate silently.**  REPRODUCED
  (/tmp/secaudit/q1): a 23-digit "limit" parses to LLONG_MAX-ish via
  strtoll with no ERANGE check (quack.c:480).  The token IS bounds-copied
  (no overread -- the fuzzer is clean), so this is semantic: an absurd
  LIMIT is accepted rather than rejected.  TASK: check errno==ERANGE and
  reject.  Example-only, low risk, listed for completeness.

#### What was checked and found CORRECT (so the list above is not read as "everything is broken")

- All 238 __os_*alloc sites check rc; 0 discard it.  ASCII-only rule
  holds across src/ man/ docs/ examples/.
- Allocator edge cases (malloc(0)/calloc(0,0)/realloc(NULL,0) non-NULL;
  calloc overflow, aligned_alloc(3,8) and (64,SIZE_MAX) -> NULL) all per
  doc.  strlcpy/strlcat truncation correct.  res acquire k=-1/COUNT/
  n=-1 -> INVAL, over-cap -> RESOURCE, release underflow clamps.  slab:
  obj_size 0 rejected, over- and underrun both detected, bad offsets ->
  NULL.  mctx overflow -> NULL.
- xtc_proc_wait_fd: fd=-1 / out=NULL / interest=0 -> INVAL; timeout 0
  and 5ms -> AGAIN+TIMEOUT; readable -> OK+READABLE; second waiter on the
  same fd -> INVAL as documented.  recv: empty+timeout0 -> AGAIN with
  *out=NULL; 0-size send/recv round-trips.  exit_pid_deadline: self/NONE
  -> INVAL; parked victim -> DELIVERED; masked victim -> DEFERRED with
  mask_depth/mask_deferred visible; paired mask nesting 2->1 leaves the
  proc alive, outer leave unwinds.  cfg session binding IS per-fiber.
- The FROZEN lock layer's binary layout is IDENTICAL to v1.0.0
  (xtc_lockmgr_opts_t 56, _stat_t 48, xtc_lock_req_t 32, xtc_lwlock_t
  128, mode values unchanged) -- the struct-growth break of 18.1 does
  not touch it.
- Parsers: 05_rexis RESP (2,000,000 inputs), 06_sqlxtc Quack JSON, and
  src/ptc/cfg.c all fuzz clean under ASan+UBSan.
- Signal-context code: the SIGSEGV/SIGBUS fault handler (proc.c
  ~2913-2960) calls only sysconf, address compares, siglongjmp or
  sigaction+raise -- no malloc/stdio/locks; stack-overflow (fault in the
  guard page) and fault-inside-crit_depth are correctly NOT contained.
  The SIGVTALRM preempt handler does relaxed atomics + three guard reads
  + a ucontext rewrite -- nothing unsafe.  The __xtc_unsafe_enter/leave
  bracket around allocator/mutex calls is what makes involuntary
  preemption safe, and the API-discipline gate protects it.
- osproc exec path closes inherited fds at the exec boundary and resets
  the signal mask in the child.  Fault handler and preempt handler are
  async-signal-safe.
- Public API test reach: 632 PUBLIC fns, 6 with zero references (19.27.15).
  Per-module: xtc_tls 24/24, bdev 8/8, osproc 10/10, xproc 9/10.  (The
  "basename never appears in test/" heuristic that flags tls_*.c and
  io_kqueue.c as untested is WRONG -- they are tested through the public
  API.  Do not cite it.)
- Toothless-assert scan: 0 unsigned `>= 0` asserts, 0 self-compares, 0
  files whose only asserts are ==XTC_OK.  The real toothlessness is
  semantic (19.27.16's iops assert; the swarm oracles fixed 2026-09-22).

#### Review-method notes worth keeping

- Four of five audit subagents died before reporting (connection errors
  at ~100 tool calls; one to a content filter on the security write-up).
  Their EVIDENCE survived in tool results and probe binaries, and every
  finding above that came from one was re-run by hand.  Lesson applied
  on the re-launches: append each finding to a file the moment it is
  established; never save the report for the end.
- A "frozen ABI unchanged" check briefly printed IDENTICAL because both
  probes had FAILED TO COMPILE and two empty files were diffed.  Check
  the compile rc before diffing outputs.
- An example with no --help handler (08_tnt) hung an audit for 50
  minutes.  19.27.18's --help lint exists because of it.

## 20. PostgreSQL multithreading roadmap -> xtc primitive map

This is the single most important section of the document for the
pitch.  Every item from the v20->v21 PG threading workplan has a
first-class xtc primitive ready (or planned).  The column on the
right is what xtc offers; the column in the middle is what the PG
workplan calls for.

| PG workplan item | What it asks for | xtc primitive |
|---|---|---|
| Thread per backend / socket / session | Per-connection async dispatch on a fixed thread pool | `xtc_proc_spawn` per connection; one process per session, mailbox-driven |
| `multithreading` GUC (on/off, runtime) | Build that supports both modes; switch at startup | `xtc_app` config flag (configure-time) + per-session adapter (runtime) |
| Cutover to threaded-only by v21 | Underpinning that is *production* by v20 | the M13a/b/c primitives (RCU + LRLock + lock manager) are production-ready; a downstream PG integration is out of scope for xtc itself (xtc ships the primitives, not the adapter) |
| Heikki's TLS branch | Find globals via `__thread` annotations as verification harness | `XTC_TLS(type, name)` ((S)4.3); used as the verification harness, then converted to `XTC_PERLOOP` or moved into `xtc_proc` state |
| Session struct (long-term) | One struct holding all per-session state | `xtc_proc` already *is* the session struct: per-process arena, mailbox, name in `xtc_reg`.  Each PG subsystem's globals become fields on the `xtc_proc` user-data struct. |
| Function-static memory audit | Find/redact every `static T x = init;` in a function | `XTC_FN_STATIC` macro ((S)4.3) + `dist/s_globals` lint forbidding bare `static`/`_Thread_local` outside `os/` |
| Interrupt / signals / timers rewrite | Replace ad-hoc signals, get to latch-based interrupt model | (S)5.1: signals -> mailbox messages, `xtc_notify` is the latch, hierarchical timer wheel in `evt/` for all timers; `dist/s_signals` lint forbids raw signal use |
| Thread primitives abstraction (`port/pg_threads.h`) | Thin wrapper over C11/pthreads/Win32 for create/join/mutex/cond | L0 `os_thread.c` + `os_mutex.c` + `os_tls.c` -- *exactly* this |
| GUCs: function-call API replacing `&global` | `GetGUC<Type>`/`SetGUC<Type>` with type-dispatched store | `xtc_cfg` ((S)2.4.6): bool->sparsemap, int/enum->indexed array, string->hash; IDs cached at compile time by `dist/s_cfg` |
| LWLock review for threaded mode | Tranche IDs and partition arrays survive threaded contention | `xtc_lwlock` ((S)13); re-benchmarked in M13b/c under threaded-mode contention before promoting |
| RCU primitive (`pg_rcu.h`) | Read-mostly graph data, relcache/syscache | `xtc_rcu` ((S)2.4.4), epoch-based reclamation, wait-free readers |
| LRLock primitive | Wait-free reads via two-copy publish/swap | `xtc_lrlock` ((S)2.4.4), per the RFC: writer uses inner `xtc_mutex` (not spinlock), oplog pre-allocated, drain-wait via `xtc_notify` |
| Memory: thread-exit cleanup hook | Per-thread `proc_exit` equivalent; on fault, supervisor restarts | `xtc_proc` cleanup runs on normal exit; faults bubble up to `xtc_supervisor` which restarts per strategy.  *Exactly* the requested model. |
| palloc / contexts review | Memory contexts that work in threaded mode | `xtc_alloc_ctx` ((S)4) wraps palloc inside a PG backend, falls back to `__os_malloc` outside |
| Logging (`/var/log`) thread-safe | `errcontext` per-thread, no torn lines | `xtc_log` ((S)2.4.5): per-loop ring buffer, single drain task, per-task `errcontext` chain |
| Proc number / thread id | 32-bit thread id + backwards-compat pid column | `xtc_pid_t` is already 32-bit `(loop_id << 24) \| local_id`; trivial to expose as both `pid` and `tid` |
| `RegisterBackgroundThread()` API | Parallel to `RegisterBackgroundWorker` for in-tree users | `xtc_proc_spawn` with options is *the* worker API; `xtc_supervisor` is `RegisterBackgroundThread` for restartable workers |
| Two-process supervisor | Thin parent restarts the multithreaded child on crash | Map: parent = `xtc_app` host process; child = a single `xtc_supervisor` rooted on the executor.  Connection acceptance moves into the child as an `xtc_proc`. |
| `setlocale` -> `uselocale` | Thread-safe locale handling | `os_locale.c` (`__os_uselocale`); bare `setlocale` lint-forbidden |
| `strerror_r` | Thread-safe errno strings | `os_errno.c` (`__os_strerror_r`); bare `strerror` lint-forbidden |
| `getopt_long` replacement | Re-entrant CLI parsing | `os_getopt.c` (`__os_getopt_long`) |
| `dlerror` review | Thread-safe dynamic-load error path | `os_dl.c` (`__os_dlerror_r`) |
| `getenv`/`setenv` audit | No racy environment writes | `os_env.c`: read-only after `xtc_app_start()`, lint-enforced |
| `PG_THREADSAFE_EXTENSION` macro | Self-declaration of thread safety | `XTC_THREADSAFE_MODULE` macro on the module boundary; `_PG_thread_init`/`_PG_thread_fini` map to `xtc_proc` per-spawn hooks |
| `xtc_supervisor` ((S)2.5) | `xtc_lock_dd_*` victim signal goes via `xtc_send`; supervisors handle the abort-and-retry envelope just like any other crash |
| Tooling: lints for new globals / statics / signals / sync | CI hard-fail on regressions | `dist/s_globals`, `dist/s_signals`, `dist/s_async`, `dist/s_cfg` -- all in (S)6.4 / (S)6.1 |
| Buildfarm threaded animals | Linux x86_64, Linux aarch64, macOS, threaded mode | xtc CI matrix in (S)3.5 -- Linux x86_64 glibc, Linux aarch64 musl, FreeBSD amd64, Windows MSVC, macOS arm64 gating; full PG-buildfarm mirror nightly |
| TSan in CI from CF1 | Threaded mode TSan-clean | `--enable-sanitize=thread` build profile; gating on every PR per (S)6.2 |
| LTO build profile | Link-time optimization | `--enable-lto` / `-Db_lto=true`; in (S)6.4 toolchain matrix |
| `THREADING.md` for core contributors | One doc on annotations, lints, GUC API, latches | `docs/threading.md` (xtc's; suitable to be lifted into `src/backend/THREADING.md`) |
| Migration guide for extension authors | Wiki page + blog post | `docs/extensions.md` covers the module boundary contract |

**Read this table as the deliverable list.**  Each row is something
xtc will do for the PG threading effort.  If a row looks weak when
we get to implementation, that is a re-design trigger for xtc, not
for PG.

---

## 21. Active build-matrix work items

The build-and-test matrix as it stands today.  Items marked `WIP`
are in progress; `BLOCKED` items list their gating dependency.

### Operating systems

| OS              | Status      | Notes |
|-----------------|-------------|-------|
| Linux glibc     | full pass   | Reference target.  283 munit + 23 PBT + shell + ASan/UBSan in CI |
| Linux musl      | full pass   | coro_fctx.c (fcontext substrate) covers the missing ucontext; full coroutine stack runs + passes |
| FreeBSD 15      | full pass   | Re-verified against the current tree: 283/283 munit (clang 19, kqueue, ucontext, OpenSSL); two mdoc errors that FreeBSD mandoc caught were fixed |
| illumos         | full pass   | Re-verified: 51/52 C suites pass, 0 fail (SunOS 5.11, gcc 13.4, solaris port backend, ucontext, OpenSSL); the earlier TLS-link drift is gone with --with-tls=auto |
| macOS           | full pass   | In per-commit CI (macos-latest, Apple Silicon): kqueue backend, full munit + DST suite. macOS/arm64 defaults to the hand-written Mach-O fcontext substrate as of 1.23.x (closing the per-switch gap; see (S)19.24 / docs/KNOWN_ISSUES.md); macOS x86-64 since the release after v2026.12.31. |
| AIX             | unsupported | OFF THE ROADMAP -- the in-tree ppc64 port compiles but is never built/run in CI and carries no support commitment (see (S)3.1 and docs/KNOWN_ISSUES.md). |

### Windows toolchains (santorini host)

Full writeup in `docs/M_WINDOWS_MATRIX.md`.

| Toolchain       | Status      | Pass count        | Gating |
|-----------------|-------------|-------------------|--------|
| MinGW64 gcc 16.1.0 | full pass | ~233 munit / 50 binaries | -- |
| Clang64 22.1.4  | partial     | 48/48 of binaries that link; 3 don't compile (POSIX-only) | Port test_net_udp / test_proc_wait_fd / test_slab_shm to Win32 |
| MSVC cl 14.50   | builds + smoke | xtc.lib (45 objs) + 5/5 smoke | Full munit suite for MSVC pending (harness VLA-param macro); see docs/M_WINDOWS_MATRIX.md |

### TLS backends

Full writeup in `docs/M_TLS_MATRIX.md`.

| Backend            | Status      | Notes |
|--------------------|-------------|-------|
| OpenSSL 3.0.10     | full pass   | 16/16 |
| LibreSSL 4.2.1     | full pass   | tls_basic 9/9, tls_server 5/5, tls_client 2/2 -- the earlier "cipher policy" hypothesis was wrong; root cause was the test harness's cert-generation shelling out to `openssl req` with no `-config`, which LibreSSL's CLI (unlike OpenSSL's) has no default for and aborts on. Fixed by writing an explicit inline `[req]`/`[dn]` config before calling `openssl req`; re-verified 2026-07 with 40x stress repeats, 0 failures |
| GnuTLS / mbedTLS / wolfSSL | full pass | each has its own `tls_<backend>.c`; all three run in per-commit CI (tls-backends job) |

### libc matrix

Full writeup in `docs/M_LIBC_MATRIX.md`.

| libc       | Status      |
|------------|-------------|
| glibc 2.40 | full pass   |
| musl 1.2.5 | full stack via coro_fctx.c (fcontext substrate) |
| MSVC UCRT  | rolled into Windows matrix above |

### Critical-review action items

From `docs/M_CRITICAL_REVIEW.md` (deep review against project claims).
Tier 0 is done; the rest are tracked here.

| Item | Status | Note |
|------|--------|------|
| A1 lrlock slot-exhaustion UAF | done | pthread_key reclamation + free list; lrlock_thread_churn regression test |
| A2 send-path integer overflow guards | done | xtc_send / xtc_svr_call / xtc_svr_cast / xtc_mctx_alloc |
| A3 standing security sweep | done | test/security/test_alloc_overflow_sweep.sh in make check |
| A4 real build/test CI (not just pages) | done | .github + .forgejo ci.yml: gcc+clang make check, plus ASan+UBSan jobs |
| A5 reconcile README platform claim with reality | done | README + GitHub CI now cover Linux (gcc/clang/ASan/UBSan/fctx), macOS, and Windows/MSVC; FreeBSD/illumos verified |
| A6 hot-path allocation claim vs xtc_send malloc | done | per-thread envelope slab pool for payloads <=256B; malloc fallback above; README claim updated; ASan-clean |
| A7 regression tests | done | idle-CPU + sup restart-intensity already covered; added work-steal fairness test (found+fixed two real stealer bugs); lrlock churn; ASan/UBSan in CI |
| A8 thread xtc_abort_source through xtc_svr_call | done | xtc_svr_call_abortable(pid,...,tok): the call returns XTC_E_ABORTED if the token fires before the reply; the server drops the reply for an aborted caller.  Covered by test/m10/test_svr.c + test/m9/test_sync.c |
| A9 Bitcask compaction/merge | done | bitcask_compact() rewrites the data file keeping only live records (LWW + tombstone erase), swaps atomically, survives reopen; examples/05_rexis, covered by test_bitcask.c test_compaction |
| A10 re-audit M17 conformance for fair comparisons | done | w5_rwratio (rwlock vs lrlock ratio sweep) exists in bench/conformance/; W1-W7 all have xtc+tokio impls, W4 parking_lot done |
| A11 document mailbox-full XTC_E_AGAIN contract | done | documented in xtc_proc.h / xtc_proc.3; cap now bounds mailbox + save queue |
| A12 per-shard API (xtc_shard_id) | DONE | xtc_shard_id/xtc_shard_count (Seastar this_shard_id); test_exec/A12_shard_id |

### PostgreSQL-on-xtc API requests (R1-R6)

From the PG threading F5/F7 integration spikes (`xtc-requests.txt`).
All stay on the runtime side of the boundary -- none make xtc learn
SQL/WAL/fmgr.

| Req | Item | Status | Lands |
|-----|------|--------|-------|
| R1 | per-fiber fault capture + single-fiber unwind (contain vs escalate) | DONE (first cut): `xtc_fault_guard_install`/`xtc_proc_recovery_arm`/`xtc_proc_critical_enter/leave`; SIGSEGV/BUS/FPE/ILL; verified glibc+musl+MSVC+UBSan; SEH + lock-release-on-exit open | M10.6 |
| R2 | length-framed transport helper (`xtc_net_send_frame`/`recv_frame`) | DONE: 4-byte BE length + payload, loop-aware (yields via wait_fd) with poll fallback; max_len OOM guard (XTC_E_RANGE); test_net_frame | io/net |
| R3 | supervised OS-process child (`xtc_osproc_spawn`) under xtc_supervisor | accept supervision unification; marshalling stays in PG glue | done: xtc_osproc_spawn shipped in src/inc/xtc_osproc.h |
| R4 | supervisor strategies (SIMPLE_OFO, REST_FOR_ONE, ONE_FOR_ALL) | DONE: all four strategies implemented + tested; SIMPLE_ONE_FOR_ONE via new xtc_sup_add_child (0-child pool grows on demand, TEMPORARY children reclaimed); test_sup 5/5, ASan-clean | M10.5 |
| R5 | per-proc loop affinity (pinned, never stolen) | confirmed already true: procs spawn pinned via xtc_async; documenting in xtc_proc.3 | done (confirm) |
| R6 | freeze the lock + glue ABI before a downstream integration | accept; name the exact lock structs on the (S)18 stable-symbol list | done: abi-stability.md's "lock layer (frozen)" section names xtc_lwlock_t/_mode_t, xtc_lrlock_t, xtc_lockmgr_t/xtc_locker_t/xtc_lock_mode_t/etc. |

Build order: R1 (gating, smallest design, biggest payoff) -> R4
SIMPLE_OFO -> R2 framing -> R3 osproc.  R1 and R3 get a design review
with the requester before their API freezes.

---

### sqlxtc next phase (examples/06_sqlxtc)

Design in `docs/M_SQLXTC_GREENFIELD.md` (clean-slate) and
`docs/M_SQLXTC_HARDFORK.md` (forking the existing engine).

**NOTE (re-scoped 2026-07):** the table below originally tracked the
DEAD SQLite-hardfork architecture (sqlite3_pcache_methods2,
sqlite3_vfs, SQLITE_CONFIG_SERIALIZED, "forking the btree").  That
fork was excised; the live engine is the NATIVE engine
(btree.c / bufmgr.c / xstore.c / wal.c) that sqlxtc-server links.  The
three concerns the old "TODO" rows named -- read concurrency, a single
WAL-writer owner, and fine-grained btree locks -- were all SOLVED in
the native engine, by different (better) means than the hardfork plan
assumed.  Rows are re-scoped to native-engine reality:

| Concern | Native-engine status | Notes |
|---------|----------------------|-------|
| read concurrency (was "COW page table") | DONE, via OLC not COW | The native bufmgr has optimistic lock coupling (bm_read_begin / per-frame version seqlock) + a lock-free hit path (ht_lookup_pin_fast, v1.29.0 item 1a): readers descend latch-free and re-validate, so a COW page table is unnecessary -- OLC gives the read concurrency the COW plan was chasing, without the copy cost.  +43% read throughput at 8 loops measured. |
| single WAL-writer owner (was "pager as a proc") | DONE | wal.c runs a dedicated wal_writer_proc (wal_writer_spawn / _pid / _stop): one xtc_proc owns WAL append, exactly the "pager as a proc" intent.  Writers hand records to it; it is the single serialization point for the log. |
| fine-grained btree locks | DONE, native | btree.c uses top-down latch coupling with fiber-yielding per-frame content latches (xtc_arwlock) + B-link right-links + parallel writers; there is no global btree lock and no "fork the btree" step (that was the hardfork).  Delete/merge and split SMOs are latch-coupled and torn-write-safe (test_btree_delete_merge, test_torn_smo). |
| async VFS via xtc_io | superseded | The old sqlite3_vfs shim is gone.  Native file I/O goes through bufmgr's do_io -> xtc_aio / the xtc_blocking pool; the async-completion path is the xtc_accel/aio fence model.  No VFS layer to make async. |

The remaining OPEN native-engine perf items are tracked in the research
track below (items 1a done; 2/3/4 open); there is no separate hardfork
storage TODO anymore.

<details><summary>Historical (DEAD hardfork storage TODO table -- kept for provenance)</summary>

| Step | Status | Scope |
|------|--------|-------|
| session-as-proc + pure parser | done | one xtc_proc per connection; Lime pre-parse |
| SQLite mutex via xtc_lwlock | done | serialized engine behind one lwlock |
| page cache via xtc_slab | done | custom sqlite3_pcache_methods2; per-cache slab (one object-size class); bounded by cache_size with LRU recycling (resident set stays at the cap under a larger working set); hit/miss/recycle stats; ASan-clean; lib + amalgamation tests |
| page cache behind xtc_lrlock | TODO | COW page table for read concurrency; builds on the slab resident set; gated on leaving SQLITE_CONFIG_SERIALIZED |
| instrumented VFS (sync) | done | custom sqlite3_vfs shim; all I/O via xtc_stats + __os_*; WAL shm path exercised; lib + amalgamation tests |
| async VFS via xtc_io | partial | xtc_blocking pool landed (offload file I/O, park the calling process) -- the mechanism xv_read/xv_write/xv_sync will use; server-wide wiring waits on a fiber-yielding lock or per-connection handles (deadlock analysis in greenfield doc) |
| pager as a proc | TODO | explicit single WAL-writer owner |
| fine-grained btree locks via xtc_lockmgr | TODO | requires forking the btree (see hard-fork doc) |

</details>

---

### sqlxtc concurrency & indexing research track (from a 2026-07 Silo / Masstree review) -- NOT STARTED

Grounded in the current engine: a shared, buffer-managed B-LINK tree
(Lehman-Yao) with fiber-yielding latch-coupling (xtc_arwlock per frame)
plus a move-right recovery step, snapshot-isolation MVCC + SSI
(version chains, commit-ts clock, GC by low-water horizon), and a
separate share-nothing sharded MVCC/2PC experiment (mvcc.c).  The
latch-coupling read descent and the global commit-timestamp counter
are the two structural scalability walls versus WiredTiger; an LSM
(TidesDB) write-ingest gap is architectural and OUT of scope for these
items.  Reviewed papers: Silo (SOSP'13), Masstree (EuroSys'12), and
their successors (Bw-tree, TicToc, Cicada, OLC, the VLDB'17 in-memory
MVCC survey).

MEASURE-FIRST discipline applies to every item below: the fiber model
means these techniques help ONLY where sqlxtc runs multi-loop with
cross-loop data sharing (the shared-btree path); under the
share-nothing mvcc.c model there is no contention to remove.  Confirm
the named bottleneck with a cross-loop benchmark BEFORE building the
fix, so we do not add OCC machinery that buys nothing on this runtime.

1. **Optimistic Lock Coupling (OLC) on the B-link tree** (Leis et al.)
   -- the highest value-for-effort item.  MEASURE-FIRST GATE: PASSED
   (2026-07, examples/06_sqlxtc/bench_btree_concurrent.c).  A pure
   read-only-tree, random-lookup, cross-loop read-scaling sweep shows
   throughput DEGRADES with more loops instead of scaling: 1 loop
   1.56M reads/s -> 8 loops 1.27M (efficiency 100% -> 10%), the
   textbook signature of cross-core contention on a shared write on
   the read DESCENT path (no splits -- read-only tree), i.e. the
   per-frame shared xtc_arwlock latch.  So OLC IS warranted on this
   runtime, and 1.56M(1 loop)/1.27M(8 loops) is its before-number.
   IMPLEMENTED (2026-07): a per-frame version SEQLOCK in bufmgr
   (bm_frame.version, odd while an exclusive holder mutates the page;
   bm_read_begin/bm_read_valid), a latch-free bt_lookup_optimistic
   descent that reads each node under the version bracket and validates
   (falls back to the latched descend_shared on repeated conflict --
   OLC is a fast path, never a correctness dependency), and OOB-safe
   btnode reads (btnode_get / node_lower_bound bounds-guard every
   offset so an optimistic read of a torn page cannot fault).  RESULT:
   the anti-scaling is GONE and throughput rose at every loop count --
   AFTER: 1 loop 1.89M, 8 loops 1.76M (was 1.27M) = +39% at 8 cores,
   and it no longer DROPS as cores are added.  Full DST 55/55
   replay-identical, ASan+UBSan clean under the concurrent MT stress
   (0 wrong values on 6562 reads vs live writers; torn-page reads never
   OOB), test_btree/test_btree_mt/test_btree_delete_merge all pass.
   Residual sub-linear scaling is NOT the read latch anymore (removed)
   -- likely the shared bufmgr frame-table / pin counters, a separate
   future target.  Keep the existing tree;
   replace the fiber R/W latches with optimistic version-locks: a
   READ validates a per-node version counter (seqlock: read version,
   read node, re-read version, retry on change / locked bit), a WRITE
   takes the actual lock.  Reads then do NO shared writes on the
   descent path -- the read-scalability win.  sqlxtc is structurally
   ~80% there: the B-link right-link + move-right recovery already
   makes a lockless descent safe against a concurrent split (a stale
   reader follows the right-link); the missing piece is the per-node
   version to validate + retry.  This is the Masstree optimistic
   read path applied incrementally, without the trie rewrite (the
   trie layout is NOT adopted -- its payoff is variable-length keys,
   not worth the rewrite here).  Directly targets the read gap vs WT.

2. **Epoch / data-driven commit-TID for the shared MVCC path**
   (Silo epoch commit; evaluate TicToc as the successor that needs
   NO global counter).  MEASURE-FIRST GATE: NOT WARRANTED YET (2026-07,
   design read of xstore.c's commit path).  The btree-backed engine
   DOES have a global commit clock (g_xclock, an HLC advanced by a CAS
   loop in hlc_tick) -- but on the commit path (xs_commit_ctx) that CAS
   is NOT the heaviest shared-state touch: a commit also runs
   xs_ssi_validate over the shared g_ssi[] array UNDER a global SSI
   mutex (xs_ssi_lock / XS_LK_SSI) and appends to the single WAL, both
   of which serialize commits more than a single-word CAS does.  The
   share-nothing mvcc.c experiment already uses PER-SHARD HLCs (no
   global counter at all -- the Silo/TicToc goal, reached another way),
   so it has nothing to remove either.  Conclusion: removing the
   counter (epoch/TicToc) would buy little while the global SSI lock +
   WAL append dominate the commit path -- do NOT build it yet.  If a
   write-scaling bench later shows the SSI lock / WAL as the wall,
   those are the targets (finer-grained SSI, group commit); the
   commit-TID counter is a distant third.  (This is the measure-first
   discipline working: the premise did not hold here, so we skip the
   OCC machinery rather than add it speculatively.)  The global commit-timestamp counter is the
   write-scalability wall as loop count grows.  Silo stamps commits
   with a coarse epoch (one thread bumps it; everyone reads it
   relaxed) so serialization order = (epoch, TID) with no contended
   counter -- and libxtc ALREADY ships the epoch primitive (xtc_rcu)
   and a per-loop-tick cadence, an unusually good fit.  TicToc derives
   the commit TID from the read/write set and removes even the epoch
   counter; SSI already tracks a read-set, so the bookkeeping partly
   exists.  MEASURE FIRST: confirm the global commit-ts counter is
   actually the bottleneck under a cross-loop write benchmark (the
   share-nothing mvcc.c may already sidestep it) before committing.
   Narrows (does not erase) the write gap vs WT; also enables
   epoch group-commit (batch fsync per epoch) on the WAL path.

3. **Additional index types (the runtime already ships the primitives)**
   -- SCOPE REASSESSED (2026-07): NOT "nearly free."  A design read
   found CREATE INDEX is PARSED BUT IGNORED in sqlxtc (no handler in
   xstore/engine/vexec) and there is NO index-type abstraction -- the
   B-link tree is hardwired as the sole storage.  So adding a usable
   cskip/chash/ART/bitmap index is not a showcase drop-in; it requires
   a whole secondary-index subsystem: a catalog entry per index, index
   MAINTENANCE on every insert/update/delete, and PLANNER integration
   to actually route a query through the index (xBestIndex/vexec).
   That is a large feature, and it is speculative (no measured need) --
   lower value than the MEASURED residual in item 1a below.  Deferred
   until either an index abstraction is built for another reason or a
   concrete workload needs a non-btree index.  The structures
   themselves (xtc_cskip, xtc_chash) already exist and are tested; only
   the sqlxtc-integration cost is what makes this expensive.  Original
   per-structure fit notes retained below for when it is picked up.
     - **Skiplist ordered index over xtc_cskip** -- the RCU ordered
       structure exists (added this arc); alternative to the B-tree
       for the ordered role.
     - **Hash secondary index over xtc_chash** -- the RCU hash table
       exists; open-addressing-without-reordering bound (arXiv
       2501.02305) a later refinement.
     - **ART (Adaptive Radix Tree), paired with OLC** -- flagship
       modern in-memory index; ART+OLC pairs with item 1.
     - **Bitmap index over gburd/sparsemap (Codeberg)** -- stretch;
       right for low-cardinality columns.

1a. **Buffer-manager frame-table lock on the read hit path** -- the
   MEASURED residual after OLC (item 1), and the read-scaling ceiling.
   **DONE (2026-07).**  bench_btree_concurrent plateaued ~1.6-1.8M at
   L=8 (efficiency ~15%, and the L=8 value COLLAPSED below the L=4
   peak) even with the content latch gone.  Root confirmed: bm_fix_pid
   -> ht_lookup_pin took a PER-BUCKET pthread_mutex on every frame
   lookup, and the ROOT frame sits in one fixed bucket (256-way stripe
   locks already existed but do nothing for repeated re-pins of the
   SAME hot page -- same bucket, same stripe), so every reader on every
   core serialized on that one bucket mutex to pin the root each
   descent.  Fix: a lock-free HIT fast path (ht_lookup_pin_fast) that
   walks the bucket chain WITHOUT the stripe mutex, using acquire loads
   on now-_Atomic bucket-head / hnext links (release-published by
   insert/remove under the mutex), try_pin (already a lock-free CAS),
   then RE-VALIDATES pid after pinning -- the same optimistic
   pin-then-recheck discipline OLC uses for page bytes.  Frames are
   never freed (recycled in place across the fixed pool), so a
   mid-walk reader can safely dereference a just-unlinked frame; the
   worst case is a stale pid caught by the recheck (falls back to the
   always-correct mutex path).  Bucket mutex retained for inserts/
   evicts (rare vs lookups).  Result at L=8: ~1.64M -> ~2.35M reads/sec
   (+43%), scaling 1.17x-and-dropping -> 1.50x-and-climbing.  Verified:
   test_bufmgr_mt (32000 pinned reads, 0 mismatches; 30231 evictions
   exercise the reissue-race path), test_btree_mt (3090 concurrent
   reads, 0 wrong values), ASan/UBSan 15/15 clean, TSan clean, full
   sqlxtc suite green.  bufmgr.c: struct bm_frame.pid/.hnext and
   struct bm.buckets[] made _Atomic; ht_lookup_pin_fast added;
   insert/remove/free paths publish with release stores.

4. **Research spike (NOT a build commitment): latch-free B-tree**
   -- evaluate whether a Bw-tree storage option is worth it GIVEN
   libxtc already provides epoch reclamation (xtc_rcu) and CAS
   primitives (the mapping table + delta records fit).  REQUIRED
   reading first: "Building a Bw-tree Takes More Than Just Buzz
   Words" (SIGMOD'18), which documents how hard it is to get right
   and may well argue FOR OLC (item 1) OVER a Bw-tree for this
   codebase.  Also survey TicToc / Cicada (OCC successors) and the
   VLDB'17 in-memory-MVCC evaluation to inform items 1-2.  Deliver a
   design note + recommendation, not code.

Sequencing: do NOT start until the macOS fixes land and a stable
version ships.  Then, by value-for-effort: item 1 (OLC) first, item 3
skiplist+hash indexes (cheap, showcase the new primitives), item 4
spike to inform item 2, then item 2 behind its measure-first gate,
then ART, then bitmap.

---

### kaka example (examples/07_kaka)

Kafka-shaped log broker; design in `examples/07_kaka/README.md`.

| Phase | Status | Scope |
|-------|--------|-------|
| 0 scaffold | done | app + supervised listener, accept/close, idle-park via xtc_proc_wait_fd |
| 1 protocol + in-memory partition | done | frame codec (6 tests) + partition log (3) + partition/conn procs + in-process PRODUCE/FETCH self-test (1) |
| 2 segmented persistence | done | CRC-framed segment files, roll at threshold, scan-recovery; plog_create_ex; 3000-record restart test |
| 3 credit-based backpressure | done | per-producer credit window; reply = credit return; in-process test: budget 4, 200 records, peak in-flight=4, all land |
| 4 consumer groups | done | single-owner coordinator proc owns all committed offsets (lock-free); commit/fetch protocol; durable via segmented plog with replay on restart; in-process tests: last-write-wins, group/partition isolation, restart recovery |
| 5 observability + budgets | done | xtc_stats counters + produce/fetch latency histograms in the partition proc; xtc_res memory budget rejects records past the cap; in-process metrics test (counters move; 12-byte cap admits exactly 3 records, rest rejected) |

---

## 22. Status (this plan is built)

This section was originally "What I want from you before we start
coding" -- a Revision-4 sign-off checklist (confirm the layer names,
C11, ISC, the milestone order, the async()/await() strategy, the
platform matrix, etc.).  All of it was settled and built long ago.  The
library is shipping at v1.49.2: M0-M17 complete ((S)9), both build
systems (autotools + meson) wired and CI-verified, the layered
os/io/evt/ptc/orc structure and the __os_*/__xtc_*/xtc_* naming
enforced by the API-discipline merge gate, deterministic simulation as
the correctness spine, and broad per-commit CI across the Tier-1
platforms.

Three things a reader should carry away from this plan, all from
2026-09 reviews and all tracked above rather than buried: the 1.x ABI
promise in (S)18.1 is NOT mechanically enforced and is already broken by
struct growth (the frozen lock layer is the exception -- it IS
byte-identical to v1.0.0); completed fibers are retained until loop
teardown ((S)19.26), in tension with the bounded-RSS goal in (S)0; and
(S)19.27 is the production-readiness gap list -- 23 tasks, 9 of them P0,
including a use-after-free in xtc_xproc_destroy, a non-atomic
xtc_lock_vec on the frozen lock ABI, supervisor restarts that overlap
their predecessors' cleanup, and TLS hostname verification that is a
no-op on two of five backends.  The library is NOT production grade until
the P0 list is empty; "1.0" in the README describes API stability, not
that.  None of this is fixed by 1.49.5.  The checklist is retired; the plan above is kept for the
architecture rationale and worked examples, and ongoing work is tracked
in the release history and (S)19.
