---
title: The public API
parent: Reference
nav_order: 3
lede: >-
  Every exported function: its header, tier, version, man page, and an example that calls it.
permalink: /reference/api-index/
---

1. TOC
{:toc}

---

This page indexes the public `xtc_*` surface.  The declarations live in
the installed headers under
[`src/inc/`](https://codeberg.org/gregburd/libxtc/src/branch/main/src/inc);
the contract for each function is its man page.  For which function to
use for what, start with [the map]({{ '/map/' | relative_url }}).  The
[function index](#function-index) at the end is generated from the tree,
and `make check` fails when it is out of date.

## The base header

`xtc.h` holds what every other header builds on: the error codes, the
version, allocation, clocks, the environment, and the CPU and memory
queries ([xtc_free(3)]({{ '/reference/api/xtc_free/' | relative_url }}),
[xtc_env(3)]({{ '/reference/api/xtc_env/' | relative_url }})).

### Library version

<!-- fragment -->
```c
const char *xtc_version_string(void);
int         xtc_version_components(int *major, int *minor, int *patch);
```

`xtc_version_string` returns the release name, a NUL-terminated
string in static storage.  An LTS release is named by its ABI level in
SemVer (`"2.1.6"`); a development release from `main` is named by its
date in CalVer (`"2026.11.24"`, or `"2026.11.24.2"` for a second
release that day).

`xtc_version_components` writes the ABI level's three numeric
components into the caller's integers and returns `XTC_OK`.  Any
`NULL` argument returns `XTC_E_INVAL` without modifying outputs.  The
ABI level gives the SONAME (`libxtc.so.3` from 3.0) and the newest symbol node
(`XTC_3.0` in 3.0.0).

For an LTS release the string and the components agree on the
leading `MAJOR.MINOR.PATCH` triple; a development release's string is
a date, and only the components give its ABI level.

See `xtc_version_string(3)`, `xtc_version_components(3)`.

### Error codes and messages

<!-- fragment -->
```c
typedef enum xtc_err {
    XTC_OK         =  0,
    XTC_E_INVAL    = -1,    /* invalid argument */
    XTC_E_NOMEM    = -2,    /* out of memory */
    XTC_E_NOSYS    = -3,    /* not implemented on this platform */
    XTC_E_RANGE    = -4,    /* numeric out of range */
    XTC_E_AGAIN    = -5,    /* try again later */
    XTC_E_INTERNAL = -6,    /* invariant violation; bug */
    XTC_E_RESOURCE = -7,    /* resource cap reached (xtc_res) */
    XTC_E_DEADLK   = -8,    /* lock-manager: deadlock victim */
    XTC_E_VERSION  = -9,    /* version mismatch (shm) */
    XTC_E_ABORTED  = -10,   /* operation cancelled via abort token */
    XTC_E_NOTFOUND = -11,   /* requested item does not exist */
    XTC_E_IO       = -12,   /* I/O error (read/write/fsync failed) */
    XTC_E_EXIST    = -13,   /* already exists (a name is taken); 2.2 */
    XTC_E_STATE    = -14    /* not allowed in this state or context; 2.2 */
} xtc_err_t;

const char *xtc_strerror(int xtc_err);
```

Below these lies the system-error band (2.2): xtc_aio and xtc_iosched
return `XTC_E_SYS(errno)` for an operating-system error the codes above
do not name, and `xtc_err_errno(rc)` recovers the errno; the rest of
the library folds such errors to `XTC_E_IO`.

`xtc_strerror` returns a stable English description.  A code in the
system-error band reads "system error: " and the C library's text;
any other code outside the known set returns `"unknown"`; the function
never returns NULL.

The exact message text for known codes is part of the API contract
and changes only on a major version bump.  See
[`abi-stability.md`]({{ '/reference/abi-stability/' | relative_url }}).

See `xtc_strerror(3)`.

### Compile-time version macros

<!-- fragment -->
```c
XTC_VERSION_STRING   /* the release name, e.g. "2026.11.24" or "2.1.6" */
XTC_VERSION_MAJOR    /* the ABI level, e.g. 2 */
XTC_VERSION_MINOR    /* 4 */
XTC_VERSION_PATCH    /* 0 */
```

These come from the installed `xtc_version.h`, which `xtc.h` includes
and the build generates from `dist/version.in` (the ABI level) and
`dist/release_name.sh` (the release name).  It also names the
build's TLS backend (`XTC_TLS_BACKEND_*`), its I/O backend
(`XTC_IO_BACKEND_*`) and `XTC_HAVE_UCONTEXT`.

### Atomics and compiler directives

<!-- fragment -->
```c
typedef enum { xtc_mo_relaxed, xtc_mo_acquire, xtc_mo_release,
               xtc_mo_acq_rel, xtc_mo_seq_cst } xtc_mo_t;

T    xtc_atomic_load_S(const T *p, xtc_mo_t mo);
void xtc_atomic_store_S(T *p, T v, xtc_mo_t mo);
T    xtc_atomic_exchange_S(T *p, T v, xtc_mo_t mo);
int  xtc_atomic_cas_S(T *p, T *expect, T desired,
                      xtc_mo_t success, xtc_mo_t failure);  /* and _weak */
T    xtc_atomic_fetch_{add,sub,and,or,xor}_S(T *p, T v, xtc_mo_t mo);
/* S: u8 i32 u32 i64 u64 long ulong llong ullong size iptr uptr;
 * xtc_atomic_{load,store,exchange,cas,cas_weak}_ptr for any T **. */
void xtc_atomic_thread_fence(xtc_mo_t mo);
void xtc_atomic_signal_fence(xtc_mo_t mo);
```

`xtc.h` brings in `xtc_atomic.h` and `xtc_compiler.h`: the library's one
atomics layer, public, all `static inline` (no call, no exported
symbol).  Each operation works on a PLAIN field (an `int`, `uint64_t`,
pointer, never `_Atomic`), so a struct holding one is valid C and C++
and needs no `/experimental:c11atomics` on MSVC.  The memory order is
always an explicit argument.  On gcc and clang the code is
instruction-for-instruction what `<stdatomic.h>` gives: they expand to
the same `__atomic` builtins.  MSVC gets an Interlocked backend.
`xtc_compiler.h` adds `XTC_LIKELY` / `XTC_UNLIKELY`, `XTC_CACHE_LINE`,
`XTC_ALIGNED(n)`, `XTC_THREAD_LOCAL`, `XTC_CPU_RELAX()` and the bit
scans `xtc_ctz64` / `xtc_clz64` / `xtc_popcount64` (and `32` forms).
The older out-of-line `xtc_atomic_i64_load` / `xtc_atomic_i64_add` stay
exported; they are the `_i64` functions with `xtc_mo_seq_cst`.  Both
headers are C only: a C++ translation unit that includes `xtc.h` sees
neither.

{% include snippet.html file="19_atomic.c" region="full" %}

See `xtc_atomic(3)`.

## Conventions

<!-- p174: updated by L-voc (shared vocabulary for waits, outcomes, and context) -->

These are the rules the surface follows today; the
[map]({{ '/map/#conventions' | relative_url }}) has the same list.

- **Outcomes.**  A function that can fail returns `int`: `XTC_OK` (0) or
  a negative `XTC_E_*` code, and writes its out-parameters only on
  success.  Some older calls return a count, a descriptor, or a byte
  count in that `int` (their pages say so), and a few return another
  type: `xtc_clock_mono` an `int64_t`, `xtc_self` a pid, the Isolate
  calls their own result enums.  A caller never reads `errno` to learn
  why a call failed.  An operating-system error the codes do not name
  is `XTC_E_SYS(errno)`; `xtc_err_errno` recovers the errno.
- **Timeouts.**  `int64_t` nanoseconds: below 0 waits forever, 0 tries
  once, above 0 bounds the wait, and a wait that runs out returns
  `XTC_E_AGAIN`.  The `*_deadline` calls of `xtc_net.h` and `xtc_tls.h`
  take an absolute `xtc_clock_mono` time instead.
- **Context.**  `XTC_E_STATE` means the call was made in the wrong
  lifecycle state or calling context.  The older process calls
  (`xtc_recv`, `xtc_proc_sleep`, `xtc_proc_wait_fd`) answer
  `XTC_E_INVAL` when called off a proc.
- **Lifecycle.**  create/destroy: the library allocates the handle.
  init/fini: caller storage.  open/close: an external resource.  start:
  begin a proc-backed handle and return.  run: block the calling thread
  driving it.  stop: ask it to end.  join: wait for it to end, then
  free it.  shutdown: stop taking new work.  detach: let go while it
  continues.
- **Options.**  A creation-time options struct is size-first and starts
  from its `XTC_*_INIT` macro; NULL means the defaults.
- **Ownership.**  `_owned` means the library takes the buffer on
  `XTC_OK` and the caller keeps it on any error.  A returned pointer is
  borrowed unless the page says to free it with `xtc_free`.
  `xtc_version_string` and `xtc_strerror` return pointers the caller
  must not free; `xtc_strerror`'s text for a system-band code lives in a
  per-thread buffer that the thread's next call overwrites.
- **Names.**  A function is `xtc_<handle>_<verb>`, where the handle is
  its first argument's type; the Erlang verbs (`xtc_self`, `xtc_send`,
  `xtc_recv`, ...) and the process-global facilities are the exceptions.
  Callback types end in `_fn`.
- **Versions.**  A function is exported in the symbol-version node of
  the release that added it (`dist/libxtc.map`; the Since column below),
  and a deprecated name keeps working until the next major version
  ([deprecations]({{ '/reference/deprecations/' | relative_url }})).

## Adding a public function

The project discipline for a new public symbol:

1. Declare the function in its public header (`src/inc/xtc.h` or the
   module's `xtc_*.h`); for modules that use `PUBLIC:` markers, add the
   marker so `dist/s_include` regenerates the `*_ext.h`.
2. Implement it in `src/<file>.c`.
3. Add a man page at `man/man3/<name>.3` documenting parameters
   and return value (lints in `test/m0/test_man_*.sh` enforce both) --
   this is what makes it appear in the generated API reference.
4. Wire its test into the suite; write the test before the
   implementation, verify it fails, then passes.
5. Run `python3 scripts/gen_api_index.py` and commit the regenerated
   index below.

## See also

- [The map]({{ '/map/' | relative_url }}) and `xtc(7)` -- which call to use for what.
- [`ARCHITECTURE.md`]({{ '/reference/architecture/' | relative_url }}) -- the layered design.
- [`abi-stability.md`]({{ '/reference/abi-stability/' | relative_url }}) -- what we promise across
  versions.
- [Testing]({{ '/testing/' | relative_url }}) -- how the claims here are verified.

## Function index

<!-- api-index:begin (generated by scripts/gen_api_index.py) -->

998 exported functions: 914 live, 84 deprecated.  911 of the live ones have an example or snippet that calls them.

| Function | Header | Tier | Since | Man page | Example |
|---|---|---|---|---|---|
| `xtc_abort_source_create` | `xtc_sync.h` | stable | XTC_3.0 | [xtc_sync(3)]({{ '/reference/api/xtc_sync/' | relative_url }}) | [22_drain/drain.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/22_drain/drain.c) |
| `xtc_abort_source_destroy` | `xtc_sync.h` | stable | XTC_3.0 | [xtc_sync(3)]({{ '/reference/api/xtc_sync/' | relative_url }}) | [22_drain/drain.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/22_drain/drain.c) |
| `xtc_abort_source_fire` | `xtc_sync.h` | stable | XTC_3.0 | [xtc_sync(3)]({{ '/reference/api/xtc_sync/' | relative_url }}) | [22_drain/drain.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/22_drain/drain.c) |
| `xtc_abort_source_token` | `xtc_sync.h` | stable | XTC_3.0 | [xtc_sync(3)]({{ '/reference/api/xtc_sync/' | relative_url }}) | [22_drain/drain.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/22_drain/drain.c) |
| `xtc_abort_token_is_aborted` | `xtc_sync.h` | stable | XTC_3.0 | [xtc_sync(3)]({{ '/reference/api/xtc_sync/' | relative_url }}) | [22_drain/drain.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/22_drain/drain.c) |
| `xtc_abort_token_reason` | `xtc_sync.h` | stable | XTC_3.0 | [xtc_sync(3)]({{ '/reference/api/xtc_sync/' | relative_url }}) | [22_drain/drain.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/22_drain/drain.c) |
| `xtc_accel_probe` | `xtc_accel.h` | experimental | XTC_3.0 | [xtc_accel(3)]({{ '/reference/api/xtc_accel/' | relative_url }}) | [36_compute/batch.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/36_compute/batch.c) |
| `xtc_accel_run_blocking` | `xtc_accel.h` | experimental | XTC_3.0 | [xtc_accel(3)]({{ '/reference/api/xtc_accel/' | relative_url }}) | [36_compute/offload.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/36_compute/offload.c) |
| `xtc_accel_wait_fence` | `xtc_accel.h` | experimental | XTC_3.0 | [xtc_accel(3)]({{ '/reference/api/xtc_accel/' | relative_url }}) | [36_compute/dst.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/36_compute/dst.c) |
| `xtc_aio_dir_read` | `xtc_aio.h` | stable | XTC_3.0 | [xtc_aio(3)]({{ '/reference/api/xtc_aio/' | relative_url }}) | [26_spool/spool.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/26_spool/spool.c) |
| `xtc_aio_fallocate` | `xtc_aio.h` | stable | XTC_3.0 | [xtc_aio(3)]({{ '/reference/api/xtc_aio/' | relative_url }}) | [06_sqlxtc/bufmgr.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/06_sqlxtc/bufmgr.c) |
| `xtc_aio_fdatasync` | `xtc_aio.h` | stable | XTC_3.0 | [xtc_aio(3)]({{ '/reference/api/xtc_aio/' | relative_url }}) | [06_sqlxtc/bufmgr.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/06_sqlxtc/bufmgr.c) |
| `xtc_aio_fsync` | `xtc_aio.h` | stable | XTC_3.0 | [xtc_aio(3)]({{ '/reference/api/xtc_aio/' | relative_url }}) | [06_sqlxtc/run.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/06_sqlxtc/run.c) |
| `xtc_aio_open` | `xtc_aio.h` | stable | XTC_3.0 | [xtc_aio(3)]({{ '/reference/api/xtc_aio/' | relative_url }}) | deprecated: use xtc_aio_open_fd |
| `xtc_aio_open_fd` | `xtc_aio.h` | stable | XTC_3.0 | [xtc_aio(3)]({{ '/reference/api/xtc_aio/' | relative_url }}) | [26_spool/spool.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/26_spool/spool.c) |
| `xtc_aio_pread` | `xtc_aio.h` | stable | XTC_3.0 | [xtc_aio(3)]({{ '/reference/api/xtc_aio/' | relative_url }}) | deprecated: use xtc_aio_read |
| `xtc_aio_preadn` | `xtc_aio.h` | stable | XTC_3.0 | [xtc_aio(3)]({{ '/reference/api/xtc_aio/' | relative_url }}) | [25_pageio/pageio.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/25_pageio/pageio.c) |
| `xtc_aio_preadv` | `xtc_aio.h` | stable | XTC_3.0 | [xtc_aio(3)]({{ '/reference/api/xtc_aio/' | relative_url }}) | deprecated: use xtc_aio_readv |
| `xtc_aio_pwrite` | `xtc_aio.h` | stable | XTC_3.0 | [xtc_aio(3)]({{ '/reference/api/xtc_aio/' | relative_url }}) | deprecated: use xtc_aio_write |
| `xtc_aio_pwritev` | `xtc_aio.h` | stable | XTC_3.0 | [xtc_aio(3)]({{ '/reference/api/xtc_aio/' | relative_url }}) | deprecated: use xtc_aio_writev |
| `xtc_aio_read` | `xtc_aio.h` | stable | XTC_3.0 | [xtc_aio(3)]({{ '/reference/api/xtc_aio/' | relative_url }}) | [06_sqlxtc/bufmgr.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/06_sqlxtc/bufmgr.c) |
| `xtc_aio_readv` | `xtc_aio.h` | stable | XTC_3.0 | [xtc_aio(3)]({{ '/reference/api/xtc_aio/' | relative_url }}) | [25_pageio/pageio.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/25_pageio/pageio.c) |
| `xtc_aio_rename` | `xtc_aio.h` | stable | XTC_3.0 | [xtc_aio(3)]({{ '/reference/api/xtc_aio/' | relative_url }}) | [26_spool/spool.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/26_spool/spool.c) |
| `xtc_aio_stat` | `xtc_aio.h` | stable | XTC_3.0 | [xtc_aio(3)]({{ '/reference/api/xtc_aio/' | relative_url }}) | [26_spool/spool.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/26_spool/spool.c) |
| `xtc_aio_submitn` | `xtc_aio.h` | stable | XTC_3.0 | [xtc_aio(3)]({{ '/reference/api/xtc_aio/' | relative_url }}) | [06_sqlxtc/bufmgr.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/06_sqlxtc/bufmgr.c) |
| `xtc_aio_sync_dir` | `xtc_aio.h` | stable | XTC_3.0 | [xtc_aio(3)]({{ '/reference/api/xtc_aio/' | relative_url }}) | [26_spool/spool.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/26_spool/spool.c) |
| `xtc_aio_sync_range` | `xtc_aio.h` | stable | XTC_3.0 | [xtc_aio(3)]({{ '/reference/api/xtc_aio/' | relative_url }}) | [06_sqlxtc/wal.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/06_sqlxtc/wal.c) |
| `xtc_aio_unlink` | `xtc_aio.h` | stable | XTC_3.0 | [xtc_aio(3)]({{ '/reference/api/xtc_aio/' | relative_url }}) | [26_spool/spool.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/26_spool/spool.c) |
| `xtc_aio_write` | `xtc_aio.h` | stable | XTC_3.0 | [xtc_aio(3)]({{ '/reference/api/xtc_aio/' | relative_url }}) | [06_sqlxtc/bufmgr.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/06_sqlxtc/bufmgr.c) |
| `xtc_aio_writev` | `xtc_aio.h` | stable | XTC_3.0 | [xtc_aio(3)]({{ '/reference/api/xtc_aio/' | relative_url }}) | [06_sqlxtc/wal.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/06_sqlxtc/wal.c) |
| `xtc_aligned_alloc` | `xtc_base.h` | stable | XTC_3.0 | [xtc_free(3)]({{ '/reference/api/xtc_free/' | relative_url }}) | [06_sqlxtc/bufmgr.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/06_sqlxtc/bufmgr.c) |
| `xtc_aligned_free` | `xtc_base.h` | stable | XTC_3.0 | [xtc_free(3)]({{ '/reference/api/xtc_free/' | relative_url }}) | [06_sqlxtc/bufmgr.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/06_sqlxtc/bufmgr.c) |
| `xtc_alloc_audit_enable` | `xtc_alloc_audit.h` | stable | XTC_3.0 | [xtc_runtime(3)]({{ '/reference/api/xtc_runtime/' | relative_url }}) | deprecated: use xtc_runtime_set_alloc_audit |
| `xtc_alloc_audit_proc_leaks` | `xtc_alloc_audit.h` | stable | XTC_3.0 | [xtc_alloc_audit(3)]({{ '/reference/api/xtc_alloc_audit/' | relative_url }}) | [27_tenants/tenants.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/27_tenants/tenants.c) |
| `xtc_alloc_audit_stats` | `xtc_alloc_audit.h` | stable | XTC_3.0 | [xtc_alloc_audit(3)]({{ '/reference/api/xtc_alloc_audit/' | relative_url }}) | [27_tenants/tenants.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/27_tenants/tenants.c) |
| `xtc_alrlock_create` | `xtc_lrlock.h` | stable | XTC_3.0 | [xtc_lrlock(3)]({{ '/reference/api/xtc_lrlock/' | relative_url }}) | [28_inventory/inventory.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/28_inventory/inventory.c) |
| `xtc_alrlock_create_ex` | `xtc_lrlock.h` | stable | XTC_3.0 | [xtc_lrlock(3)]({{ '/reference/api/xtc_lrlock/' | relative_url }}) | [28_inventory/inventory.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/28_inventory/inventory.c) |
| `xtc_amutex_create` | `xtc_sync.h` | stable | XTC_3.0 | [xtc_sync(3)]({{ '/reference/api/xtc_sync/' | relative_url }}) | [06_sqlxtc/conn.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/06_sqlxtc/conn.c) |
| `xtc_amutex_create_ex` | `xtc_sync.h` | stable | XTC_3.0 | [xtc_sync(3)]({{ '/reference/api/xtc_sync/' | relative_url }}) | deprecated: use xtc_amutex_create_flags |
| `xtc_amutex_create_flags` | `xtc_sync.h` | stable | XTC_3.0 | [xtc_sync(3)]({{ '/reference/api/xtc_sync/' | relative_url }}) | [22_drain/drain.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/22_drain/drain.c) |
| `xtc_amutex_destroy` | `xtc_sync.h` | stable | XTC_3.0 | [xtc_sync(3)]({{ '/reference/api/xtc_sync/' | relative_url }}) | [06_sqlxtc/conn.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/06_sqlxtc/conn.c) |
| `xtc_amutex_lock` | `xtc_sync.h` | stable | XTC_3.0 | [xtc_sync(3)]({{ '/reference/api/xtc_sync/' | relative_url }}) | [06_sqlxtc/conn.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/06_sqlxtc/conn.c) |
| `xtc_amutex_static` | `xtc_sync.h` | stable | XTC_3.0 | [xtc_sync(3)]({{ '/reference/api/xtc_sync/' | relative_url }}) | [06_sqlxtc/xstore.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/06_sqlxtc/xstore.c) |
| `xtc_amutex_try_lock` | `xtc_sync.h` | stable | XTC_3.0 | [xtc_sync(3)]({{ '/reference/api/xtc_sync/' | relative_url }}) | [06_sqlxtc/xstore.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/06_sqlxtc/xstore.c) |
| `xtc_amutex_unlock` | `xtc_sync.h` | stable | XTC_3.0 | [xtc_sync(3)]({{ '/reference/api/xtc_sync/' | relative_url }}) | [06_sqlxtc/conn.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/06_sqlxtc/conn.c) |
| `xtc_app_create` | `xtc_app.h` | stable | XTC_3.0 | [xtc_app(3)]({{ '/reference/api/xtc_app/' | relative_url }}) | [03_supervised_app.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/03_supervised_app.c) |
| `xtc_app_destroy` | `xtc_app.h` | stable | XTC_3.0 | [xtc_app(3)]({{ '/reference/api/xtc_app/' | relative_url }}) | [03_supervised_app.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/03_supervised_app.c) |
| `xtc_app_drain_on_signal` | `xtc_app.h` | stable | XTC_3.0 | [xtc_app(3)]({{ '/reference/api/xtc_app/' | relative_url }}) | [06_sqlxtc/main.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/06_sqlxtc/main.c) |
| `xtc_app_exec` | `xtc_app.h` | stable | XTC_3.0 | [xtc_app(3)]({{ '/reference/api/xtc_app/' | relative_url }}) | [05_rexis/main.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/05_rexis/main.c) |
| `xtc_app_is_shutdown_msg` | `xtc_app.h` | stable | XTC_3.0 | [xtc_app(3)]({{ '/reference/api/xtc_app/' | relative_url }}) | [06_sqlxtc/main.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/06_sqlxtc/main.c) |
| `xtc_app_loop` | `xtc_app.h` | stable | XTC_3.0 | [xtc_app(3)]({{ '/reference/api/xtc_app/' | relative_url }}) | [03_supervised_app.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/03_supervised_app.c) |
| `xtc_app_registry` | `xtc_app.h` | stable | XTC_3.0 | [xtc_app(3)]({{ '/reference/api/xtc_app/' | relative_url }}) | [05_rexis/main.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/05_rexis/main.c) |
| `xtc_app_run` | `xtc_app.h` | stable | XTC_3.0 | [xtc_app(3)]({{ '/reference/api/xtc_app/' | relative_url }}) | [03_supervised_app.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/03_supervised_app.c) |
| `xtc_app_shutdown` | `xtc_app.h` | stable | XTC_3.0 | [xtc_app(3)]({{ '/reference/api/xtc_app/' | relative_url }}) | [30_sandbox/ocrd.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/30_sandbox/ocrd.c) |
| `xtc_app_start` | `xtc_app.h` | stable | XTC_3.0 | [xtc_app(3)]({{ '/reference/api/xtc_app/' | relative_url }}) | [03_supervised_app.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/03_supervised_app.c) |
| `xtc_app_stop` | `xtc_app.h` | stable | XTC_3.0 | [xtc_app(3)]({{ '/reference/api/xtc_app/' | relative_url }}) | [03_supervised_app.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/03_supervised_app.c) |
| `xtc_app_supervisor` | `xtc_app.h` | stable | XTC_3.0 | [xtc_app(3)]({{ '/reference/api/xtc_app/' | relative_url }}) | [30_sandbox/ocrd.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/30_sandbox/ocrd.c) |
| `xtc_arena_group_add` | `xtc_mctx.h` | stable | XTC_3.0 | [xtc_mctx(3)]({{ '/reference/api/xtc_mctx/' | relative_url }}) | [27_tenants/tenants.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/27_tenants/tenants.c) |
| `xtc_arena_group_create` | `xtc_mctx.h` | stable | XTC_3.0 | [xtc_mctx(3)]({{ '/reference/api/xtc_mctx/' | relative_url }}) | [27_tenants/tenants.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/27_tenants/tenants.c) |
| `xtc_arena_group_destroy` | `xtc_mctx.h` | stable | XTC_3.0 | [xtc_mctx(3)]({{ '/reference/api/xtc_mctx/' | relative_url }}) | [27_tenants/tenants.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/27_tenants/tenants.c) |
| `xtc_arena_group_discard` | `xtc_mctx.h` | stable | XTC_3.0 | [xtc_mctx(3)]({{ '/reference/api/xtc_mctx/' | relative_url }}) | [27_tenants/tenants.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/27_tenants/tenants.c) |
| `xtc_arena_group_mctx` | `xtc_mctx.h` | stable | XTC_3.0 | [xtc_mctx(3)]({{ '/reference/api/xtc_mctx/' | relative_url }}) | [27_tenants/tenants.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/27_tenants/tenants.c) |
| `xtc_arena_group_size` | `xtc_mctx.h` | stable | XTC_3.0 | [xtc_mctx(3)]({{ '/reference/api/xtc_mctx/' | relative_url }}) | [27_tenants/tenants.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/27_tenants/tenants.c) |
| `xtc_arwlock_create` | `xtc_sync.h` | stable | XTC_3.0 | [xtc_sync(3)]({{ '/reference/api/xtc_sync/' | relative_url }}) | [05_rexis/db.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/05_rexis/db.c) |
| `xtc_arwlock_destroy` | `xtc_sync.h` | stable | XTC_3.0 | [xtc_sync(3)]({{ '/reference/api/xtc_sync/' | relative_url }}) | [05_rexis/db.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/05_rexis/db.c) |
| `xtc_arwlock_rdlock` | `xtc_sync.h` | stable | XTC_3.0 | [xtc_sync(3)]({{ '/reference/api/xtc_sync/' | relative_url }}) | [05_rexis/db.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/05_rexis/db.c) |
| `xtc_arwlock_unlock` | `xtc_sync.h` | stable | XTC_3.0 | [xtc_sync(3)]({{ '/reference/api/xtc_sync/' | relative_url }}) | [05_rexis/db.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/05_rexis/db.c) |
| `xtc_arwlock_wrlock` | `xtc_sync.h` | stable | XTC_3.0 | [xtc_sync(3)]({{ '/reference/api/xtc_sync/' | relative_url }}) | [05_rexis/db.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/05_rexis/db.c) |
| `xtc_async` | `xtc_async.h` | stable | XTC_3.0 | [xtc_async(3)]({{ '/reference/api/xtc_async/' | relative_url }}) | deprecated: use xtc_coro_spawn |
| `xtc_atomic_i64_add` | `xtc_base.h` | stable | XTC_3.0 | [xtc_free(3)]({{ '/reference/api/xtc_free/' | relative_url }}) | [05_rexis/conn.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/05_rexis/conn.c) |
| `xtc_atomic_i64_load` | `xtc_base.h` | stable | XTC_3.0 | [xtc_free(3)]({{ '/reference/api/xtc_free/' | relative_url }}) | [05_rexis/conn.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/05_rexis/conn.c) |
| `xtc_atomic_pid_load` | `xtc_proc.h` | stable | XTC_3.0 | [xtc_proc(3)]({{ '/reference/api/xtc_proc/' | relative_url }}) | [05_rexis/conn.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/05_rexis/conn.c) |
| `xtc_atomic_pid_store` | `xtc_proc.h` | stable | XTC_3.0 | [xtc_proc(3)]({{ '/reference/api/xtc_proc/' | relative_url }}) | [05_rexis/conn.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/05_rexis/conn.c) |
| `xtc_await` | `xtc_async.h` | stable | XTC_3.0 | [xtc_async(3)]({{ '/reference/api/xtc_async/' | relative_url }}) | deprecated: use xtc_coro_join |
| `xtc_barrier_create` | `xtc_sync.h` | stable | XTC_3.0 | [xtc_sync(3)]({{ '/reference/api/xtc_sync/' | relative_url }}) | [19_edgeacl/edgeacl.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/19_edgeacl/edgeacl.c) |
| `xtc_barrier_create_opts` | `xtc_sync.h` | stable | XTC_3.0 | [xtc_sync(3)]({{ '/reference/api/xtc_sync/' | relative_url }}) | [22_drain/drain.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/22_drain/drain.c) |
| `xtc_barrier_destroy` | `xtc_sync.h` | stable | XTC_3.0 | [xtc_sync(3)]({{ '/reference/api/xtc_sync/' | relative_url }}) | [19_edgeacl/edgeacl.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/19_edgeacl/edgeacl.c) |
| `xtc_barrier_wait` | `xtc_sync.h` | stable | XTC_3.0 | [xtc_sync(3)]({{ '/reference/api/xtc_sync/' | relative_url }}) | [19_edgeacl/edgeacl.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/19_edgeacl/edgeacl.c) |
| `xtc_batch_cancel` | `xtc_batch.h` | experimental | XTC_3.0 | [xtc_batch(3)]({{ '/reference/api/xtc_batch/' | relative_url }}) | [12_continuous_batching/main.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/12_continuous_batching/main.c) |
| `xtc_batch_cancel_mt` | `xtc_batch.h` | experimental | XTC_3.0 | [xtc_batch(3)]({{ '/reference/api/xtc_batch/' | relative_url }}) | deprecated: use xtc_batch_post_cancel |
| `xtc_batch_change_mt` | `xtc_batch.h` | experimental | XTC_3.0 | [xtc_batch(3)]({{ '/reference/api/xtc_batch/' | relative_url }}) | deprecated: use xtc_batch_post_change |
| `xtc_batch_close` | `xtc_batch.h` | experimental | XTC_3.0 | [xtc_batch(3)]({{ '/reference/api/xtc_batch/' | relative_url }}) | deprecated: use xtc_batch_shutdown |
| `xtc_batch_create` | `xtc_batch.h` | experimental | XTC_3.0 | [xtc_batch(3)]({{ '/reference/api/xtc_batch/' | relative_url }}) | [12_continuous_batching/main.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/12_continuous_batching/main.c) |
| `xtc_batch_create_async` | `xtc_batch.h` | experimental | XTC_3.0 | [xtc_batch(3)]({{ '/reference/api/xtc_batch/' | relative_url }}) | [13_gpu_batching/mandel.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/13_gpu_batching/mandel.c) |
| `xtc_batch_destroy` | `xtc_batch.h` | experimental | XTC_3.0 | [xtc_batch(3)]({{ '/reference/api/xtc_batch/' | relative_url }}) | [12_continuous_batching/main.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/12_continuous_batching/main.c) |
| `xtc_batch_get_async_stats` | `xtc_batch.h` | experimental | XTC_3.0 | [xtc_batch(3)]({{ '/reference/api/xtc_batch/' | relative_url }}) | [36_compute/batch.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/36_compute/batch.c) |
| `xtc_batch_get_stats` | `xtc_batch.h` | experimental | XTC_3.0 | [xtc_batch(3)]({{ '/reference/api/xtc_batch/' | relative_url }}) | [12_continuous_batching/main.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/12_continuous_batching/main.c) |
| `xtc_batch_loop_for_device` | `xtc_batch.h` | experimental | XTC_3.0 | [xtc_batch(3)]({{ '/reference/api/xtc_batch/' | relative_url }}) | [36_compute/batch.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/36_compute/batch.c) |
| `xtc_batch_post` | `xtc_batch.h` | experimental | XTC_3.0 | [xtc_batch(3)]({{ '/reference/api/xtc_batch/' | relative_url }}) | [36_compute/batch.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/36_compute/batch.c) |
| `xtc_batch_post_cancel` | `xtc_batch.h` | experimental | XTC_3.0 | [xtc_batch(3)]({{ '/reference/api/xtc_batch/' | relative_url }}) | [36_compute/batch.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/36_compute/batch.c) |
| `xtc_batch_post_change` | `xtc_batch.h` | experimental | XTC_3.0 | [xtc_batch(3)]({{ '/reference/api/xtc_batch/' | relative_url }}) | [36_compute/batch.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/36_compute/batch.c) |
| `xtc_batch_post_preempt` | `xtc_batch.h` | experimental | XTC_3.0 | [xtc_batch(3)]({{ '/reference/api/xtc_batch/' | relative_url }}) | [36_compute/batch.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/36_compute/batch.c) |
| `xtc_batch_post_recharge` | `xtc_batch.h` | experimental | XTC_3.0 | [xtc_batch(3)]({{ '/reference/api/xtc_batch/' | relative_url }}) | [36_compute/batch.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/36_compute/batch.c) |
| `xtc_batch_post_resume` | `xtc_batch.h` | experimental | XTC_3.0 | [xtc_batch(3)]({{ '/reference/api/xtc_batch/' | relative_url }}) | [36_compute/batch.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/36_compute/batch.c) |
| `xtc_batch_preempt` | `xtc_batch.h` | experimental | XTC_3.0 | [xtc_batch(3)]({{ '/reference/api/xtc_batch/' | relative_url }}) | [36_compute/batch.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/36_compute/batch.c) |
| `xtc_batch_preempt_mt` | `xtc_batch.h` | experimental | XTC_3.0 | [xtc_batch(3)]({{ '/reference/api/xtc_batch/' | relative_url }}) | deprecated: use xtc_batch_post_preempt |
| `xtc_batch_recharge` | `xtc_batch.h` | experimental | XTC_3.0 | [xtc_batch(3)]({{ '/reference/api/xtc_batch/' | relative_url }}) | [36_compute/batch.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/36_compute/batch.c) |
| `xtc_batch_recharge_mt` | `xtc_batch.h` | experimental | XTC_3.0 | [xtc_batch(3)]({{ '/reference/api/xtc_batch/' | relative_url }}) | deprecated: use xtc_batch_post_recharge |
| `xtc_batch_resume` | `xtc_batch.h` | experimental | XTC_3.0 | [xtc_batch(3)]({{ '/reference/api/xtc_batch/' | relative_url }}) | [12_continuous_batching/main.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/12_continuous_batching/main.c) |
| `xtc_batch_resume_mt` | `xtc_batch.h` | experimental | XTC_3.0 | [xtc_batch(3)]({{ '/reference/api/xtc_batch/' | relative_url }}) | deprecated: use xtc_batch_post_resume |
| `xtc_batch_route` | `xtc_batch.h` | experimental | XTC_3.0 | [xtc_batch(3)]({{ '/reference/api/xtc_batch/' | relative_url }}) | [36_compute/batch.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/36_compute/batch.c) |
| `xtc_batch_router_create` | `xtc_batch.h` | experimental | XTC_3.0 | [xtc_batch(3)]({{ '/reference/api/xtc_batch/' | relative_url }}) | [36_compute/batch.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/36_compute/batch.c) |
| `xtc_batch_router_destroy` | `xtc_batch.h` | experimental | XTC_3.0 | [xtc_batch(3)]({{ '/reference/api/xtc_batch/' | relative_url }}) | [36_compute/batch.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/36_compute/batch.c) |
| `xtc_batch_shutdown` | `xtc_batch.h` | experimental | XTC_3.0 | [xtc_batch(3)]({{ '/reference/api/xtc_batch/' | relative_url }}) | [12_continuous_batching/main.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/12_continuous_batching/main.c) |
| `xtc_batch_submit` | `xtc_batch.h` | experimental | XTC_3.0 | [xtc_batch(3)]({{ '/reference/api/xtc_batch/' | relative_url }}) | [12_continuous_batching/main.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/12_continuous_batching/main.c) |
| `xtc_batch_submit_mt` | `xtc_batch.h` | experimental | XTC_3.0 | [xtc_batch(3)]({{ '/reference/api/xtc_batch/' | relative_url }}) | deprecated: use xtc_batch_post |
| `xtc_bdev_capacity` | `xtc_bdev.h` | stable | XTC_3.0 | [xtc_bdev(3)]({{ '/reference/api/xtc_bdev/' | relative_url }}) | [25_pageio/pageio.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/25_pageio/pageio.c) |
| `xtc_bdev_close` | `xtc_bdev.h` | stable | XTC_3.0 | [xtc_bdev(3)]({{ '/reference/api/xtc_bdev/' | relative_url }}) | [25_pageio/pageio.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/25_pageio/pageio.c) |
| `xtc_bdev_flush` | `xtc_bdev.h` | stable | XTC_3.0 | [xtc_bdev(3)]({{ '/reference/api/xtc_bdev/' | relative_url }}) | [25_pageio/pageio.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/25_pageio/pageio.c) |
| `xtc_bdev_get_fd` | `xtc_bdev.h` | stable | XTC_3.0 | [xtc_bdev(3)]({{ '/reference/api/xtc_bdev/' | relative_url }}) | [25_pageio/pageio.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/25_pageio/pageio.c) |
| `xtc_bdev_logical_sector` | `xtc_bdev.h` | stable | XTC_3.0 | [xtc_bdev(3)]({{ '/reference/api/xtc_bdev/' | relative_url }}) | [25_pageio/pageio.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/25_pageio/pageio.c) |
| `xtc_bdev_mem_align` | `xtc_bdev.h` | stable | XTC_3.0 | [xtc_bdev(3)]({{ '/reference/api/xtc_bdev/' | relative_url }}) | [25_pageio/pageio.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/25_pageio/pageio.c) |
| `xtc_bdev_open` | `xtc_bdev.h` | stable | XTC_3.0 | [xtc_bdev(3)]({{ '/reference/api/xtc_bdev/' | relative_url }}) | [25_pageio/pageio.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/25_pageio/pageio.c) |
| `xtc_bdev_physical_sector` | `xtc_bdev.h` | stable | XTC_3.0 | [xtc_bdev(3)]({{ '/reference/api/xtc_bdev/' | relative_url }}) | [25_pageio/pageio.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/25_pageio/pageio.c) |
| `xtc_bdev_pread` | `xtc_bdev.h` | stable | XTC_3.0 | [xtc_bdev(3)]({{ '/reference/api/xtc_bdev/' | relative_url }}) | [25_pageio/pageio.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/25_pageio/pageio.c) |
| `xtc_bdev_pwrite` | `xtc_bdev.h` | stable | XTC_3.0 | [xtc_bdev(3)]({{ '/reference/api/xtc_bdev/' | relative_url }}) | [25_pageio/pageio.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/25_pageio/pageio.c) |
| `xtc_blocking_pool_size` | `xtc_blocking.h` | stable | XTC_3.0 | [xtc_runtime(3)]({{ '/reference/api/xtc_runtime/' | relative_url }}) | deprecated: use xtc_runtime_set_blocking_threads |
| `xtc_blocking_run` | `xtc_blocking.h` | stable | XTC_3.0 | [xtc_blocking(3)]({{ '/reference/api/xtc_blocking/' | relative_url }}) | [06_sqlxtc/bufmgr.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/06_sqlxtc/bufmgr.c) |
| `xtc_blocking_run_off_loop` | `xtc_blocking.h` | stable | XTC_3.0 | [xtc_blocking(3)]({{ '/reference/api/xtc_blocking/' | relative_url }}) | [22_drain/drain.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/22_drain/drain.c) |
| `xtc_blocking_shutdown` | `xtc_blocking.h` | stable | XTC_3.0 | [xtc_blocking(3)]({{ '/reference/api/xtc_blocking/' | relative_url }}) | [22_drain/drain.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/22_drain/drain.c) |
| `xtc_blocking_stat` | `xtc_blocking.h` | stable | XTC_3.0 | [xtc_blocking(3)]({{ '/reference/api/xtc_blocking/' | relative_url }}) | [34_observe/observe.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/34_observe/observe.c) |
| `xtc_blocking_submit` | `xtc_blocking.h` | stable | XTC_3.0 | [xtc_blocking(3)]({{ '/reference/api/xtc_blocking/' | relative_url }}) | [06_sqlxtc/main.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/06_sqlxtc/main.c) |
| `xtc_bloom_add` | `xtc_prob.h` | stable | XTC_3.0 | [xtc_prob(3)]({{ '/reference/api/xtc_prob/' | relative_url }}) | [18_clickstream/clickstream.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/18_clickstream/clickstream.c) |
| `xtc_bloom_create` | `xtc_prob.h` | stable | XTC_3.0 | [xtc_prob(3)]({{ '/reference/api/xtc_prob/' | relative_url }}) | [18_clickstream/clickstream.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/18_clickstream/clickstream.c) |
| `xtc_bloom_destroy` | `xtc_prob.h` | stable | XTC_3.0 | [xtc_prob(3)]({{ '/reference/api/xtc_prob/' | relative_url }}) | [18_clickstream/clickstream.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/18_clickstream/clickstream.c) |
| `xtc_bloom_fini` | `xtc_prob.h` | stable | XTC_3.0 | [xtc_prob(3)]({{ '/reference/api/xtc_prob/' | relative_url }}) | deprecated: use xtc_bloom_destroy |
| `xtc_bloom_init` | `xtc_prob.h` | stable | XTC_3.0 | [xtc_prob(3)]({{ '/reference/api/xtc_prob/' | relative_url }}) | deprecated: use xtc_bloom_create |
| `xtc_bloom_maybe_contains` | `xtc_prob.h` | stable | XTC_3.0 | [xtc_prob(3)]({{ '/reference/api/xtc_prob/' | relative_url }}) | [18_clickstream/clickstream.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/18_clickstream/clickstream.c) |
| `xtc_bracket` | `xtc_proc.h` | stable | XTC_3.0 | [xtc_scope(3)]({{ '/reference/api/xtc_scope/' | relative_url }}) | [snippet 07_resource_scope.c](https://codeberg.org/gregburd/libxtc/src/branch/main/docs/_includes/snippets/07_resource_scope.c) |
| `xtc_calloc` | `xtc_base.h` | stable | XTC_3.0 | [xtc_free(3)]({{ '/reference/api/xtc_free/' | relative_url }}) | [03_supervised_app.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/03_supervised_app.c) |
| `xtc_cancel_poll` | `xtc_proc.h` | stable | XTC_3.0 | [xtc_scope(3)]({{ '/reference/api/xtc_scope/' | relative_url }}) | [24_sessions/sessions.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/24_sessions/sessions.c) |
| `xtc_cancel_requested` | `xtc_proc.h` | stable | XTC_3.0 | [xtc_scope(3)]({{ '/reference/api/xtc_scope/' | relative_url }}) | [06_sqlxtc/engine.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/06_sqlxtc/engine.c) |
| `xtc_cfg_count` | `xtc_cfg.h` | stable | XTC_3.0 | [xtc_cfg(3)]({{ '/reference/api/xtc_cfg/' | relative_url }}) | [33_confd/confd.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/33_confd/confd.c) |
| `xtc_cfg_get_bool` | `xtc_cfg.h` | stable | XTC_3.0 | [xtc_cfg(3)]({{ '/reference/api/xtc_cfg/' | relative_url }}) | [33_confd/confd.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/33_confd/confd.c) |
| `xtc_cfg_get_double` | `xtc_cfg.h` | stable | XTC_3.0 | [xtc_cfg(3)]({{ '/reference/api/xtc_cfg/' | relative_url }}) | [33_confd/confd.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/33_confd/confd.c) |
| `xtc_cfg_get_enum` | `xtc_cfg.h` | stable | XTC_3.0 | [xtc_cfg(3)]({{ '/reference/api/xtc_cfg/' | relative_url }}) | [19_edgeacl/edgeacl.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/19_edgeacl/edgeacl.c) |
| `xtc_cfg_get_int` | `xtc_cfg.h` | stable | XTC_3.0 | [xtc_cfg(3)]({{ '/reference/api/xtc_cfg/' | relative_url }}) | [33_confd/confd.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/33_confd/confd.c) |
| `xtc_cfg_get_int64` | `xtc_cfg.h` | stable | XTC_3.0 | [xtc_cfg(3)]({{ '/reference/api/xtc_cfg/' | relative_url }}) | [33_confd/confd.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/33_confd/confd.c) |
| `xtc_cfg_get_string` | `xtc_cfg.h` | stable | XTC_3.0 | [xtc_cfg(3)]({{ '/reference/api/xtc_cfg/' | relative_url }}) | [33_confd/confd.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/33_confd/confd.c) |
| `xtc_cfg_get_string_copy` | `xtc_cfg.h` | stable | XTC_3.0 | [xtc_cfg(3)]({{ '/reference/api/xtc_cfg/' | relative_url }}) | [33_confd/confd.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/33_confd/confd.c) |
| `xtc_cfg_kind` | `xtc_cfg.h` | stable | XTC_3.0 | [xtc_cfg(3)]({{ '/reference/api/xtc_cfg/' | relative_url }}) | [33_confd/confd.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/33_confd/confd.c) |
| `xtc_cfg_load_file` | `xtc_cfg.h` | stable | XTC_3.0 | [xtc_cfg(3)]({{ '/reference/api/xtc_cfg/' | relative_url }}) | [33_confd/confd.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/33_confd/confd.c) |
| `xtc_cfg_ref` | `xtc_cfg.h` | stable | XTC_3.0 | [xtc_cfg(3)]({{ '/reference/api/xtc_cfg/' | relative_url }}) | [19_edgeacl/edgeacl.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/19_edgeacl/edgeacl.c) |
| `xtc_cfg_ref_get_bool` | `xtc_cfg.h` | stable | XTC_3.0 | [xtc_cfg(3)]({{ '/reference/api/xtc_cfg/' | relative_url }}) | [33_confd/confd.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/33_confd/confd.c) |
| `xtc_cfg_ref_get_double` | `xtc_cfg.h` | stable | XTC_3.0 | [xtc_cfg(3)]({{ '/reference/api/xtc_cfg/' | relative_url }}) | [33_confd/confd.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/33_confd/confd.c) |
| `xtc_cfg_ref_get_enum` | `xtc_cfg.h` | stable | XTC_3.0 | [xtc_cfg(3)]({{ '/reference/api/xtc_cfg/' | relative_url }}) | [19_edgeacl/edgeacl.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/19_edgeacl/edgeacl.c) |
| `xtc_cfg_ref_get_int` | `xtc_cfg.h` | stable | XTC_3.0 | [xtc_cfg(3)]({{ '/reference/api/xtc_cfg/' | relative_url }}) | [33_confd/confd.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/33_confd/confd.c) |
| `xtc_cfg_ref_get_int64` | `xtc_cfg.h` | stable | XTC_3.0 | [xtc_cfg(3)]({{ '/reference/api/xtc_cfg/' | relative_url }}) | [33_confd/confd.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/33_confd/confd.c) |
| `xtc_cfg_ref_get_string` | `xtc_cfg.h` | stable | XTC_3.0 | [xtc_cfg(3)]({{ '/reference/api/xtc_cfg/' | relative_url }}) | [33_confd/confd.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/33_confd/confd.c) |
| `xtc_cfg_register` | `xtc_cfg.h` | stable | XTC_3.0 | [xtc_cfg(3)]({{ '/reference/api/xtc_cfg/' | relative_url }}) | [19_edgeacl/edgeacl.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/19_edgeacl/edgeacl.c) |
| `xtc_cfg_reload` | `xtc_cfg.h` | stable | XTC_3.0 | [xtc_cfg(3)]({{ '/reference/api/xtc_cfg/' | relative_url }}) | [33_confd/confd.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/33_confd/confd.c) |
| `xtc_cfg_session_abort` | `xtc_cfg.h` | stable | XTC_3.0 | [xtc_cfg(3)]({{ '/reference/api/xtc_cfg/' | relative_url }}) | [19_edgeacl/edgeacl.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/19_edgeacl/edgeacl.c) |
| `xtc_cfg_session_bind` | `xtc_cfg.h` | stable | XTC_3.0 | [xtc_cfg(3)]({{ '/reference/api/xtc_cfg/' | relative_url }}) | [19_edgeacl/edgeacl.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/19_edgeacl/edgeacl.c) |
| `xtc_cfg_session_commit` | `xtc_cfg.h` | stable | XTC_3.0 | [xtc_cfg(3)]({{ '/reference/api/xtc_cfg/' | relative_url }}) | [33_confd/confd.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/33_confd/confd.c) |
| `xtc_cfg_session_create` | `xtc_cfg.h` | stable | XTC_3.0 | [xtc_cfg(3)]({{ '/reference/api/xtc_cfg/' | relative_url }}) | [19_edgeacl/edgeacl.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/19_edgeacl/edgeacl.c) |
| `xtc_cfg_session_current` | `xtc_cfg.h` | stable | XTC_3.0 | [xtc_cfg(3)]({{ '/reference/api/xtc_cfg/' | relative_url }}) | [33_confd/confd.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/33_confd/confd.c) |
| `xtc_cfg_session_destroy` | `xtc_cfg.h` | stable | XTC_3.0 | [xtc_cfg(3)]({{ '/reference/api/xtc_cfg/' | relative_url }}) | [19_edgeacl/edgeacl.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/19_edgeacl/edgeacl.c) |
| `xtc_cfg_session_push` | `xtc_cfg.h` | stable | XTC_3.0 | [xtc_cfg(3)]({{ '/reference/api/xtc_cfg/' | relative_url }}) | [19_edgeacl/edgeacl.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/19_edgeacl/edgeacl.c) |
| `xtc_cfg_session_reset` | `xtc_cfg.h` | stable | XTC_3.0 | [xtc_cfg(3)]({{ '/reference/api/xtc_cfg/' | relative_url }}) | [33_confd/confd.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/33_confd/confd.c) |
| `xtc_cfg_session_set_bool` | `xtc_cfg.h` | stable | XTC_3.0 | [xtc_cfg(3)]({{ '/reference/api/xtc_cfg/' | relative_url }}) | [33_confd/confd.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/33_confd/confd.c) |
| `xtc_cfg_session_set_double` | `xtc_cfg.h` | stable | XTC_3.0 | [xtc_cfg(3)]({{ '/reference/api/xtc_cfg/' | relative_url }}) | [33_confd/confd.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/33_confd/confd.c) |
| `xtc_cfg_session_set_enum` | `xtc_cfg.h` | stable | XTC_3.0 | [xtc_cfg(3)]({{ '/reference/api/xtc_cfg/' | relative_url }}) | [19_edgeacl/edgeacl.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/19_edgeacl/edgeacl.c) |
| `xtc_cfg_session_set_int` | `xtc_cfg.h` | stable | XTC_3.0 | [xtc_cfg(3)]({{ '/reference/api/xtc_cfg/' | relative_url }}) | [33_confd/confd.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/33_confd/confd.c) |
| `xtc_cfg_session_set_int64` | `xtc_cfg.h` | stable | XTC_3.0 | [xtc_cfg(3)]({{ '/reference/api/xtc_cfg/' | relative_url }}) | [33_confd/confd.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/33_confd/confd.c) |
| `xtc_cfg_session_set_string` | `xtc_cfg.h` | stable | XTC_3.0 | [xtc_cfg(3)]({{ '/reference/api/xtc_cfg/' | relative_url }}) | [33_confd/confd.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/33_confd/confd.c) |
| `xtc_cfg_session_source` | `xtc_cfg.h` | stable | XTC_3.0 | [xtc_cfg(3)]({{ '/reference/api/xtc_cfg/' | relative_url }}) | [19_edgeacl/edgeacl.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/19_edgeacl/edgeacl.c) |
| `xtc_cfg_set_bool` | `xtc_cfg.h` | stable | XTC_3.0 | [xtc_cfg(3)]({{ '/reference/api/xtc_cfg/' | relative_url }}) | [33_confd/confd.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/33_confd/confd.c) |
| `xtc_cfg_set_double` | `xtc_cfg.h` | stable | XTC_3.0 | [xtc_cfg(3)]({{ '/reference/api/xtc_cfg/' | relative_url }}) | [33_confd/confd.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/33_confd/confd.c) |
| `xtc_cfg_set_enum` | `xtc_cfg.h` | stable | XTC_3.0 | [xtc_cfg(3)]({{ '/reference/api/xtc_cfg/' | relative_url }}) | [19_edgeacl/edgeacl.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/19_edgeacl/edgeacl.c) |
| `xtc_cfg_set_int` | `xtc_cfg.h` | stable | XTC_3.0 | [xtc_cfg(3)]({{ '/reference/api/xtc_cfg/' | relative_url }}) | [33_confd/confd.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/33_confd/confd.c) |
| `xtc_cfg_set_int64` | `xtc_cfg.h` | stable | XTC_3.0 | [xtc_cfg(3)]({{ '/reference/api/xtc_cfg/' | relative_url }}) | [33_confd/confd.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/33_confd/confd.c) |
| `xtc_cfg_set_string` | `xtc_cfg.h` | stable | XTC_3.0 | [xtc_cfg(3)]({{ '/reference/api/xtc_cfg/' | relative_url }}) | [33_confd/confd.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/33_confd/confd.c) |
| `xtc_cfg_ssn_set_bool` | `xtc_cfg.h` | stable | XTC_3.0 | [xtc_cfg(3)]({{ '/reference/api/xtc_cfg/' | relative_url }}) | deprecated: use xtc_cfg_session_set_bool |
| `xtc_cfg_ssn_set_double` | `xtc_cfg.h` | stable | XTC_3.0 | [xtc_cfg(3)]({{ '/reference/api/xtc_cfg/' | relative_url }}) | deprecated: use xtc_cfg_session_set_double |
| `xtc_cfg_ssn_set_enum` | `xtc_cfg.h` | stable | XTC_3.0 | [xtc_cfg(3)]({{ '/reference/api/xtc_cfg/' | relative_url }}) | deprecated: use xtc_cfg_session_set_enum |
| `xtc_cfg_ssn_set_int` | `xtc_cfg.h` | stable | XTC_3.0 | [xtc_cfg(3)]({{ '/reference/api/xtc_cfg/' | relative_url }}) | deprecated: use xtc_cfg_session_set_int |
| `xtc_cfg_ssn_set_int64` | `xtc_cfg.h` | stable | XTC_3.0 | [xtc_cfg(3)]({{ '/reference/api/xtc_cfg/' | relative_url }}) | deprecated: use xtc_cfg_session_set_int64 |
| `xtc_cfg_ssn_set_string` | `xtc_cfg.h` | stable | XTC_3.0 | [xtc_cfg(3)]({{ '/reference/api/xtc_cfg/' | relative_url }}) | deprecated: use xtc_cfg_session_set_string |
| `xtc_cfg_unregister` | `xtc_cfg.h` | stable | XTC_3.0 | [xtc_cfg(3)]({{ '/reference/api/xtc_cfg/' | relative_url }}) | [19_edgeacl/edgeacl.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/19_edgeacl/edgeacl.c) |
| `xtc_chan_broadcast_create` | `xtc_chan.h` | stable | XTC_3.0 | [xtc_chan(3)]({{ '/reference/api/xtc_chan/' | relative_url }}) | [21_logship/logship.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/21_logship/logship.c) |
| `xtc_chan_broadcast_destroy` | `xtc_chan.h` | stable | XTC_3.0 | [xtc_chan(3)]({{ '/reference/api/xtc_chan/' | relative_url }}) | [21_logship/logship.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/21_logship/logship.c) |
| `xtc_chan_broadcast_recv` | `xtc_chan.h` | stable | XTC_3.0 | [xtc_chan(3)]({{ '/reference/api/xtc_chan/' | relative_url }}) | [21_logship/logship.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/21_logship/logship.c) |
| `xtc_chan_broadcast_recv_set_waker` | `xtc_chan.h` | stable | XTC_3.0 | [xtc_chan(3)]({{ '/reference/api/xtc_chan/' | relative_url }}) | [21_logship/logship.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/21_logship/logship.c) |
| `xtc_chan_broadcast_recv_timeout` | `xtc_chan.h` | stable | XTC_3.0 | [xtc_chan(3)]({{ '/reference/api/xtc_chan/' | relative_url }}) | [snippet 30_chan_wait.c](https://codeberg.org/gregburd/libxtc/src/branch/main/docs/_includes/snippets/30_chan_wait.c) |
| `xtc_chan_broadcast_send` | `xtc_chan.h` | stable | XTC_3.0 | [xtc_chan(3)]({{ '/reference/api/xtc_chan/' | relative_url }}) | [21_logship/logship.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/21_logship/logship.c) |
| `xtc_chan_broadcast_subscribe` | `xtc_chan.h` | stable | XTC_3.0 | [xtc_chan(3)]({{ '/reference/api/xtc_chan/' | relative_url }}) | [21_logship/logship.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/21_logship/logship.c) |
| `xtc_chan_broadcast_unsubscribe` | `xtc_chan.h` | stable | XTC_3.0 | [xtc_chan(3)]({{ '/reference/api/xtc_chan/' | relative_url }}) | [21_logship/logship.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/21_logship/logship.c) |
| `xtc_chan_demand_ask` | `xtc_chan.h` | stable | XTC_3.0 | [xtc_chan(3)]({{ '/reference/api/xtc_chan/' | relative_url }}) | [21_logship/logship.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/21_logship/logship.c) |
| `xtc_chan_demand_close` | `xtc_chan.h` | stable | XTC_3.0 | [xtc_chan(3)]({{ '/reference/api/xtc_chan/' | relative_url }}) | deprecated: use xtc_chan_demand_shutdown |
| `xtc_chan_demand_create` | `xtc_chan.h` | stable | XTC_3.0 | [xtc_chan(3)]({{ '/reference/api/xtc_chan/' | relative_url }}) | [21_logship/logship.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/21_logship/logship.c) |
| `xtc_chan_demand_destroy` | `xtc_chan.h` | stable | XTC_3.0 | [xtc_chan(3)]({{ '/reference/api/xtc_chan/' | relative_url }}) | [21_logship/logship.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/21_logship/logship.c) |
| `xtc_chan_demand_len` | `xtc_chan.h` | stable | XTC_3.0 | [xtc_chan(3)]({{ '/reference/api/xtc_chan/' | relative_url }}) | [21_logship/logship.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/21_logship/logship.c) |
| `xtc_chan_demand_outstanding` | `xtc_chan.h` | stable | XTC_3.0 | [xtc_chan(3)]({{ '/reference/api/xtc_chan/' | relative_url }}) | [21_logship/logship.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/21_logship/logship.c) |
| `xtc_chan_demand_recv` | `xtc_chan.h` | stable | XTC_3.0 | [xtc_chan(3)]({{ '/reference/api/xtc_chan/' | relative_url }}) | [snippet 30_chan_wait.c](https://codeberg.org/gregburd/libxtc/src/branch/main/docs/_includes/snippets/30_chan_wait.c) |
| `xtc_chan_demand_send` | `xtc_chan.h` | stable | XTC_3.0 | [xtc_chan(3)]({{ '/reference/api/xtc_chan/' | relative_url }}) | [21_logship/logship.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/21_logship/logship.c) |
| `xtc_chan_demand_send_timeout` | `xtc_chan.h` | stable | XTC_3.0 | [xtc_chan(3)]({{ '/reference/api/xtc_chan/' | relative_url }}) | [32_relay/relay.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/32_relay/relay.c) |
| `xtc_chan_demand_set_consumer_waker` | `xtc_chan.h` | stable | XTC_3.0 | [xtc_chan(3)]({{ '/reference/api/xtc_chan/' | relative_url }}) | [21_logship/logship.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/21_logship/logship.c) |
| `xtc_chan_demand_set_producer_waker` | `xtc_chan.h` | stable | XTC_3.0 | [xtc_chan(3)]({{ '/reference/api/xtc_chan/' | relative_url }}) | [21_logship/logship.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/21_logship/logship.c) |
| `xtc_chan_demand_shutdown` | `xtc_chan.h` | stable | XTC_3.0 | [xtc_chan(3)]({{ '/reference/api/xtc_chan/' | relative_url }}) | [21_logship/logship.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/21_logship/logship.c) |
| `xtc_chan_demand_try_recv` | `xtc_chan.h` | stable | XTC_3.0 | [xtc_chan(3)]({{ '/reference/api/xtc_chan/' | relative_url }}) | [21_logship/logship.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/21_logship/logship.c) |
| `xtc_chan_mpmc_close` | `xtc_chan.h` | stable | XTC_3.0 | [xtc_chan(3)]({{ '/reference/api/xtc_chan/' | relative_url }}) | deprecated: use xtc_chan_mpmc_shutdown |
| `xtc_chan_mpmc_create` | `xtc_chan.h` | stable | XTC_3.0 | [xtc_chan(3)]({{ '/reference/api/xtc_chan/' | relative_url }}) | [21_logship/logship.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/21_logship/logship.c) |
| `xtc_chan_mpmc_destroy` | `xtc_chan.h` | stable | XTC_3.0 | [xtc_chan(3)]({{ '/reference/api/xtc_chan/' | relative_url }}) | [21_logship/logship.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/21_logship/logship.c) |
| `xtc_chan_mpmc_len` | `xtc_chan.h` | stable | XTC_3.0 | [xtc_chan(3)]({{ '/reference/api/xtc_chan/' | relative_url }}) | [21_logship/logship.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/21_logship/logship.c) |
| `xtc_chan_mpmc_recv` | `xtc_chan.h` | stable | XTC_3.0 | [xtc_chan(3)]({{ '/reference/api/xtc_chan/' | relative_url }}) | [21_logship/logship.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/21_logship/logship.c) |
| `xtc_chan_mpmc_send` | `xtc_chan.h` | stable | XTC_3.0 | [xtc_chan(3)]({{ '/reference/api/xtc_chan/' | relative_url }}) | [snippet 30_chan_wait.c](https://codeberg.org/gregburd/libxtc/src/branch/main/docs/_includes/snippets/30_chan_wait.c) |
| `xtc_chan_mpmc_set_recv_waker` | `xtc_chan.h` | stable | XTC_3.0 | [xtc_chan(3)]({{ '/reference/api/xtc_chan/' | relative_url }}) | [snippet 30_chan_wait.c](https://codeberg.org/gregburd/libxtc/src/branch/main/docs/_includes/snippets/30_chan_wait.c) |
| `xtc_chan_mpmc_set_send_waker` | `xtc_chan.h` | stable | XTC_3.0 | [xtc_chan(3)]({{ '/reference/api/xtc_chan/' | relative_url }}) | [snippet 30_chan_wait.c](https://codeberg.org/gregburd/libxtc/src/branch/main/docs/_includes/snippets/30_chan_wait.c) |
| `xtc_chan_mpmc_shutdown` | `xtc_chan.h` | stable | XTC_3.0 | [xtc_chan(3)]({{ '/reference/api/xtc_chan/' | relative_url }}) | [21_logship/logship.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/21_logship/logship.c) |
| `xtc_chan_mpmc_try_recv` | `xtc_chan.h` | stable | XTC_3.0 | [xtc_chan(3)]({{ '/reference/api/xtc_chan/' | relative_url }}) | [21_logship/logship.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/21_logship/logship.c) |
| `xtc_chan_mpmc_try_send` | `xtc_chan.h` | stable | XTC_3.0 | [xtc_chan(3)]({{ '/reference/api/xtc_chan/' | relative_url }}) | [21_logship/logship.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/21_logship/logship.c) |
| `xtc_chan_mpsc_close` | `xtc_chan.h` | stable | XTC_3.0 | [xtc_chan(3)]({{ '/reference/api/xtc_chan/' | relative_url }}) | deprecated: use xtc_chan_mpsc_shutdown |
| `xtc_chan_mpsc_create` | `xtc_chan.h` | stable | XTC_3.0 | [xtc_chan(3)]({{ '/reference/api/xtc_chan/' | relative_url }}) | [21_logship/logship.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/21_logship/logship.c) |
| `xtc_chan_mpsc_destroy` | `xtc_chan.h` | stable | XTC_3.0 | [xtc_chan(3)]({{ '/reference/api/xtc_chan/' | relative_url }}) | [21_logship/logship.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/21_logship/logship.c) |
| `xtc_chan_mpsc_len` | `xtc_chan.h` | stable | XTC_3.0 | [xtc_chan(3)]({{ '/reference/api/xtc_chan/' | relative_url }}) | [21_logship/logship.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/21_logship/logship.c) |
| `xtc_chan_mpsc_recv` | `xtc_chan.h` | stable | XTC_3.0 | [xtc_chan(3)]({{ '/reference/api/xtc_chan/' | relative_url }}) | [snippet 30_chan_wait.c](https://codeberg.org/gregburd/libxtc/src/branch/main/docs/_includes/snippets/30_chan_wait.c) |
| `xtc_chan_mpsc_send` | `xtc_chan.h` | stable | XTC_3.0 | [xtc_chan(3)]({{ '/reference/api/xtc_chan/' | relative_url }}) | [21_logship/logship.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/21_logship/logship.c) |
| `xtc_chan_mpsc_set_send_waker` | `xtc_chan.h` | stable | XTC_3.0 | [xtc_chan(3)]({{ '/reference/api/xtc_chan/' | relative_url }}) | [snippet 30_chan_wait.c](https://codeberg.org/gregburd/libxtc/src/branch/main/docs/_includes/snippets/30_chan_wait.c) |
| `xtc_chan_mpsc_set_waker` | `xtc_chan.h` | stable | XTC_3.0 | [xtc_chan(3)]({{ '/reference/api/xtc_chan/' | relative_url }}) | [21_logship/logship.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/21_logship/logship.c) |
| `xtc_chan_mpsc_shutdown` | `xtc_chan.h` | stable | XTC_3.0 | [xtc_chan(3)]({{ '/reference/api/xtc_chan/' | relative_url }}) | [21_logship/logship.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/21_logship/logship.c) |
| `xtc_chan_mpsc_try_recv` | `xtc_chan.h` | stable | XTC_3.0 | [xtc_chan(3)]({{ '/reference/api/xtc_chan/' | relative_url }}) | [21_logship/logship.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/21_logship/logship.c) |
| `xtc_chan_mpsc_try_send` | `xtc_chan.h` | stable | XTC_3.0 | [xtc_chan(3)]({{ '/reference/api/xtc_chan/' | relative_url }}) | [21_logship/logship.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/21_logship/logship.c) |
| `xtc_chan_oneshot_create` | `xtc_chan.h` | stable | XTC_3.0 | [xtc_chan(3)]({{ '/reference/api/xtc_chan/' | relative_url }}) | [21_logship/logship.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/21_logship/logship.c) |
| `xtc_chan_oneshot_destroy` | `xtc_chan.h` | stable | XTC_3.0 | [xtc_chan(3)]({{ '/reference/api/xtc_chan/' | relative_url }}) | [21_logship/logship.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/21_logship/logship.c) |
| `xtc_chan_oneshot_recv` | `xtc_chan.h` | stable | XTC_3.0 | [xtc_chan(3)]({{ '/reference/api/xtc_chan/' | relative_url }}) | [snippet 30_chan_wait.c](https://codeberg.org/gregburd/libxtc/src/branch/main/docs/_includes/snippets/30_chan_wait.c) |
| `xtc_chan_oneshot_send` | `xtc_chan.h` | stable | XTC_3.0 | [xtc_chan(3)]({{ '/reference/api/xtc_chan/' | relative_url }}) | [21_logship/logship.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/21_logship/logship.c) |
| `xtc_chan_oneshot_set_waker` | `xtc_chan.h` | stable | XTC_3.0 | [xtc_chan(3)]({{ '/reference/api/xtc_chan/' | relative_url }}) | [21_logship/logship.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/21_logship/logship.c) |
| `xtc_chan_oneshot_try_recv` | `xtc_chan.h` | stable | XTC_3.0 | [xtc_chan(3)]({{ '/reference/api/xtc_chan/' | relative_url }}) | [21_logship/logship.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/21_logship/logship.c) |
| `xtc_chan_watch_create` | `xtc_chan.h` | stable | XTC_3.0 | [xtc_chan(3)]({{ '/reference/api/xtc_chan/' | relative_url }}) | [21_logship/logship.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/21_logship/logship.c) |
| `xtc_chan_watch_destroy` | `xtc_chan.h` | stable | XTC_3.0 | [xtc_chan(3)]({{ '/reference/api/xtc_chan/' | relative_url }}) | [21_logship/logship.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/21_logship/logship.c) |
| `xtc_chan_watch_recv` | `xtc_chan.h` | stable | XTC_3.0 | [xtc_chan(3)]({{ '/reference/api/xtc_chan/' | relative_url }}) | [21_logship/logship.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/21_logship/logship.c) |
| `xtc_chan_watch_send` | `xtc_chan.h` | stable | XTC_3.0 | [xtc_chan(3)]({{ '/reference/api/xtc_chan/' | relative_url }}) | [21_logship/logship.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/21_logship/logship.c) |
| `xtc_chash_create` | `xtc_chash.h` | stable | XTC_3.0 | [xtc_chash(3)]({{ '/reference/api/xtc_chash/' | relative_url }}) | [11_lorb/lob.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/11_lorb/lob.c) |
| `xtc_chash_destroy` | `xtc_chash.h` | stable | XTC_3.0 | [xtc_chash(3)]({{ '/reference/api/xtc_chash/' | relative_url }}) | [11_lorb/lob.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/11_lorb/lob.c) |
| `xtc_chash_get` | `xtc_chash.h` | stable | XTC_3.0 | [xtc_chash(3)]({{ '/reference/api/xtc_chash/' | relative_url }}) | [11_lorb/lob.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/11_lorb/lob.c) |
| `xtc_chash_get_auto_shrink` | `xtc_chash.h` | stable | XTC_3.0 | [xtc_chash(3)]({{ '/reference/api/xtc_chash/' | relative_url }}) | [27_tenants/tenants.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/27_tenants/tenants.c) |
| `xtc_chash_insert` | `xtc_chash.h` | stable | XTC_3.0 | [xtc_chash(3)]({{ '/reference/api/xtc_chash/' | relative_url }}) | [11_lorb/lob.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/11_lorb/lob.c) |
| `xtc_chash_remove` | `xtc_chash.h` | stable | XTC_3.0 | [xtc_chash(3)]({{ '/reference/api/xtc_chash/' | relative_url }}) | [11_lorb/lob.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/11_lorb/lob.c) |
| `xtc_chash_set_auto_shrink` | `xtc_chash.h` | stable | XTC_3.0 | [xtc_chash(3)]({{ '/reference/api/xtc_chash/' | relative_url }}) | [27_tenants/tenants.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/27_tenants/tenants.c) |
| `xtc_chash_size` | `xtc_chash.h` | stable | XTC_3.0 | [xtc_chash(3)]({{ '/reference/api/xtc_chash/' | relative_url }}) | [27_tenants/tenants.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/27_tenants/tenants.c) |
| `xtc_clock_mono` | `xtc_base.h` | stable | XTC_3.0 | [xtc_free(3)]({{ '/reference/api/xtc_free/' | relative_url }}) | [05_rexis/bitcask.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/05_rexis/bitcask.c) |
| `xtc_clock_real` | `xtc_base.h` | stable | XTC_3.0 | [xtc_free(3)]({{ '/reference/api/xtc_free/' | relative_url }}) | [05_rexis/bitcask.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/05_rexis/bitcask.c) |
| `xtc_coro_join` | `xtc_async.h` | stable | XTC_3.0 | [xtc_async(3)]({{ '/reference/api/xtc_async/' | relative_url }}) | [01_hello_async.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/01_hello_async.c) |
| `xtc_coro_spawn` | `xtc_async.h` | stable | XTC_3.0 | [xtc_async(3)]({{ '/reference/api/xtc_async/' | relative_url }}) | [01_hello_async.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/01_hello_async.c) |
| `xtc_counter_add` | `xtc_stats.h` | stable | XTC_3.0 | [xtc_stats(3)]({{ '/reference/api/xtc_stats/' | relative_url }}) | [07_kaka/metrics.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/07_kaka/metrics.c) |
| `xtc_counter_create` | `xtc_stats.h` | stable | XTC_3.0 | [xtc_stats(3)]({{ '/reference/api/xtc_stats/' | relative_url }}) | [05_rexis/metrics.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/05_rexis/metrics.c) |
| `xtc_counter_destroy` | `xtc_stats.h` | stable | XTC_3.0 | [xtc_stats(3)]({{ '/reference/api/xtc_stats/' | relative_url }}) | [snippet stats_prometheus.c](https://codeberg.org/gregburd/libxtc/src/branch/main/docs/_includes/snippets/stats_prometheus.c) |
| `xtc_counter_inc` | `xtc_stats.h` | stable | XTC_3.0 | [xtc_stats(3)]({{ '/reference/api/xtc_stats/' | relative_url }}) | [05_rexis/cmd.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/05_rexis/cmd.c) |
| `xtc_counter_read` | `xtc_stats.h` | stable | XTC_3.0 | [xtc_stats(3)]({{ '/reference/api/xtc_stats/' | relative_url }}) | [05_rexis/cmd.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/05_rexis/cmd.c) |
| `xtc_cpu_quota` | `xtc_base.h` | stable | XTC_3.0 | [xtc_free(3)]({{ '/reference/api/xtc_free/' | relative_url }}) | [36_compute/offload.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/36_compute/offload.c) |
| `xtc_crash_handler_install` | `xtc_dump.h` | stable | XTC_3.0 | [xtc_dump(3)]({{ '/reference/api/xtc_dump/' | relative_url }}) | [33_confd/confd.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/33_confd/confd.c) |
| `xtc_credit_acquire` | `xtc_credit.h` | stable | XTC_3.0 | [xtc_credit(3)]({{ '/reference/api/xtc_credit/' | relative_url }}) | [32_relay/relay.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/32_relay/relay.c) |
| `xtc_credit_create` | `xtc_credit.h` | stable | XTC_3.0 | [xtc_credit(3)]({{ '/reference/api/xtc_credit/' | relative_url }}) | [07_kaka/broker.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/07_kaka/broker.c) |
| `xtc_credit_destroy` | `xtc_credit.h` | stable | XTC_3.0 | [xtc_credit(3)]({{ '/reference/api/xtc_credit/' | relative_url }}) | [07_kaka/broker.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/07_kaka/broker.c) |
| `xtc_credit_in_flight` | `xtc_credit.h` | stable | XTC_3.0 | [xtc_credit(3)]({{ '/reference/api/xtc_credit/' | relative_url }}) | [32_relay/relay.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/32_relay/relay.c) |
| `xtc_credit_peak` | `xtc_credit.h` | stable | XTC_3.0 | [xtc_credit(3)]({{ '/reference/api/xtc_credit/' | relative_url }}) | [07_kaka/broker.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/07_kaka/broker.c) |
| `xtc_credit_release` | `xtc_credit.h` | stable | XTC_3.0 | [xtc_credit(3)]({{ '/reference/api/xtc_credit/' | relative_url }}) | [07_kaka/broker.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/07_kaka/broker.c) |
| `xtc_credit_try_acquire` | `xtc_credit.h` | stable | XTC_3.0 | [xtc_credit(3)]({{ '/reference/api/xtc_credit/' | relative_url }}) | [07_kaka/broker.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/07_kaka/broker.c) |
| `xtc_credit_window` | `xtc_credit.h` | stable | XTC_3.0 | [xtc_credit(3)]({{ '/reference/api/xtc_credit/' | relative_url }}) | [32_relay/relay.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/32_relay/relay.c) |
| `xtc_cskip_create` | `xtc_cskip.h` | stable | XTC_3.0 | [xtc_cskip(3)]({{ '/reference/api/xtc_cskip/' | relative_url }}) | [06_sqlxtc/keydir.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/06_sqlxtc/keydir.c) |
| `xtc_cskip_destroy` | `xtc_cskip.h` | stable | XTC_3.0 | [xtc_cskip(3)]({{ '/reference/api/xtc_cskip/' | relative_url }}) | [06_sqlxtc/keydir.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/06_sqlxtc/keydir.c) |
| `xtc_cskip_floor` | `xtc_cskip.h` | stable | XTC_3.0 | [xtc_cskip(3)]({{ '/reference/api/xtc_cskip/' | relative_url }}) | [06_sqlxtc/keydir.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/06_sqlxtc/keydir.c) |
| `xtc_cskip_get` | `xtc_cskip.h` | stable | XTC_3.0 | [xtc_cskip(3)]({{ '/reference/api/xtc_cskip/' | relative_url }}) | [06_sqlxtc/keydir.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/06_sqlxtc/keydir.c) |
| `xtc_cskip_insert` | `xtc_cskip.h` | stable | XTC_3.0 | [xtc_cskip(3)]({{ '/reference/api/xtc_cskip/' | relative_url }}) | [06_sqlxtc/keydir.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/06_sqlxtc/keydir.c) |
| `xtc_cskip_min` | `xtc_cskip.h` | stable | XTC_3.0 | [xtc_cskip(3)]({{ '/reference/api/xtc_cskip/' | relative_url }}) | [06_sqlxtc/keydir.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/06_sqlxtc/keydir.c) |
| `xtc_cskip_remove` | `xtc_cskip.h` | stable | XTC_3.0 | [xtc_cskip(3)]({{ '/reference/api/xtc_cskip/' | relative_url }}) | [06_sqlxtc/keydir.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/06_sqlxtc/keydir.c) |
| `xtc_cskip_size` | `xtc_cskip.h` | stable | XTC_3.0 | [xtc_cskip(3)]({{ '/reference/api/xtc_cskip/' | relative_url }}) | [19_edgeacl/edgeacl.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/19_edgeacl/edgeacl.c) |
| `xtc_demonitor` | `xtc_proc.h` | stable | XTC_3.0 | [xtc_proc(3)]({{ '/reference/api/xtc_proc/' | relative_url }}) | [24_sessions/sessions.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/24_sessions/sessions.c) |
| `xtc_dio_sched_best` | `xtc_dio_sched.h` | experimental | XTC_3.0 | [xtc_dio_sched(3)]({{ '/reference/api/xtc_dio_sched/' | relative_url }}) | [25_pageio/pageio.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/25_pageio/pageio.c) |
| `xtc_dio_sched_create` | `xtc_dio_sched.h` | experimental | XTC_3.0 | [xtc_dio_sched(3)]({{ '/reference/api/xtc_dio_sched/' | relative_url }}) | [06_sqlxtc/bufmgr.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/06_sqlxtc/bufmgr.c) |
| `xtc_dio_sched_current` | `xtc_dio_sched.h` | experimental | XTC_3.0 | [xtc_dio_sched(3)]({{ '/reference/api/xtc_dio_sched/' | relative_url }}) | [06_sqlxtc/bufmgr.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/06_sqlxtc/bufmgr.c) |
| `xtc_dio_sched_destroy` | `xtc_dio_sched.h` | experimental | XTC_3.0 | [xtc_dio_sched(3)]({{ '/reference/api/xtc_dio_sched/' | relative_url }}) | [06_sqlxtc/bufmgr.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/06_sqlxtc/bufmgr.c) |
| `xtc_dio_sched_generation` | `xtc_dio_sched.h` | experimental | XTC_3.0 | [xtc_dio_sched(3)]({{ '/reference/api/xtc_dio_sched/' | relative_url }}) | [25_pageio/pageio.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/25_pageio/pageio.c) |
| `xtc_dio_sched_mutation_rate` | `xtc_dio_sched.h` | experimental | XTC_3.0 | [xtc_dio_sched(3)]({{ '/reference/api/xtc_dio_sched/' | relative_url }}) | [25_pageio/pageio.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/25_pageio/pageio.c) |
| `xtc_dio_sched_report` | `xtc_dio_sched.h` | experimental | XTC_3.0 | [xtc_dio_sched(3)]({{ '/reference/api/xtc_dio_sched/' | relative_url }}) | [25_pageio/pageio.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/25_pageio/pageio.c) |
| `xtc_dio_sched_report_multi` | `xtc_dio_sched.h` | experimental | XTC_3.0 | [xtc_dio_sched(3)]({{ '/reference/api/xtc_dio_sched/' | relative_url }}) | [06_sqlxtc/bufmgr.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/06_sqlxtc/bufmgr.c) |
| `xtc_dispatch` | `xtc_dispatch.h` | stable | XTC_3.0 | [xtc_dispatch(3)]({{ '/reference/api/xtc_dispatch/' | relative_url }}) | [22_drain/drain.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/22_drain/drain.c) |
| `xtc_dispatch_cancel` | `xtc_dispatch.h` | stable | XTC_3.0 | [xtc_dispatch(3)]({{ '/reference/api/xtc_dispatch/' | relative_url }}) | [22_drain/drain.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/22_drain/drain.c) |
| `xtc_dispatch_detach` | `xtc_dispatch.h` | stable | XTC_3.0 | [xtc_dispatch(3)]({{ '/reference/api/xtc_dispatch/' | relative_url }}) | [22_drain/drain.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/22_drain/drain.c) |
| `xtc_dispatch_handle_free` | `xtc_dispatch.h` | stable | XTC_3.0 | [xtc_dispatch(3)]({{ '/reference/api/xtc_dispatch/' | relative_url }}) | deprecated: use xtc_dispatch_detach |
| `xtc_dist_count` | `xtc_stats.h` | stable | XTC_3.0 | [xtc_stats(3)]({{ '/reference/api/xtc_stats/' | relative_url }}) | [snippet stats_dist.c](https://codeberg.org/gregburd/libxtc/src/branch/main/docs/_includes/snippets/stats_dist.c) |
| `xtc_dist_create` | `xtc_stats.h` | stable | XTC_3.0 | [xtc_stats(3)]({{ '/reference/api/xtc_stats/' | relative_url }}) | [snippet stats_dist.c](https://codeberg.org/gregburd/libxtc/src/branch/main/docs/_includes/snippets/stats_dist.c) |
| `xtc_dist_destroy` | `xtc_stats.h` | stable | XTC_3.0 | [xtc_stats(3)]({{ '/reference/api/xtc_stats/' | relative_url }}) | [snippet stats_dist.c](https://codeberg.org/gregburd/libxtc/src/branch/main/docs/_includes/snippets/stats_dist.c) |
| `xtc_dist_mean` | `xtc_stats.h` | stable | XTC_3.0 | [xtc_stats(3)]({{ '/reference/api/xtc_stats/' | relative_url }}) | [snippet stats_dist.c](https://codeberg.org/gregburd/libxtc/src/branch/main/docs/_includes/snippets/stats_dist.c) |
| `xtc_dist_record` | `xtc_stats.h` | stable | XTC_3.0 | [xtc_stats(3)]({{ '/reference/api/xtc_stats/' | relative_url }}) | [snippet stats_dist.c](https://codeberg.org/gregburd/libxtc/src/branch/main/docs/_includes/snippets/stats_dist.c) |
| `xtc_dist_stddev` | `xtc_stats.h` | stable | XTC_3.0 | [xtc_stats(3)]({{ '/reference/api/xtc_stats/' | relative_url }}) | [snippet stats_dist.c](https://codeberg.org/gregburd/libxtc/src/branch/main/docs/_includes/snippets/stats_dist.c) |
| `xtc_dist_variance` | `xtc_stats.h` | stable | XTC_3.0 | [xtc_stats(3)]({{ '/reference/api/xtc_stats/' | relative_url }}) | [snippet stats_dist.c](https://codeberg.org/gregburd/libxtc/src/branch/main/docs/_includes/snippets/stats_dist.c) |
| `xtc_dns_resolve` | `xtc_net.h` | stable | XTC_3.0 | [xtc_net(3)]({{ '/reference/api/xtc_net/' | relative_url }}) | [31_discod/discod.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/31_discod/discod.c) |
| `xtc_dns_resolve_deadline` | `xtc_net.h` | stable | XTC_3.0 | [xtc_net(3)]({{ '/reference/api/xtc_net/' | relative_url }}) | [31_discod/discod.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/31_discod/discod.c) |
| `xtc_down_decode` | `xtc_proc.h` | stable | XTC_3.0 | [xtc_proc(3)]({{ '/reference/api/xtc_proc/' | relative_url }}) | [06_sqlxtc/engine.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/06_sqlxtc/engine.c) |
| `xtc_down_decode_ex` | `xtc_proc.h` | stable | XTC_3.0 | [xtc_proc(3)]({{ '/reference/api/xtc_proc/' | relative_url }}) | deprecated: use xtc_down_info |
| `xtc_down_info` | `xtc_proc.h` | stable | XTC_3.0 | [xtc_proc(3)]({{ '/reference/api/xtc_proc/' | relative_url }}) | [05_rexis/main.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/05_rexis/main.c) |
| `xtc_dump` | `xtc_dump.h` | stable | XTC_3.0 | [xtc_dump(3)]({{ '/reference/api/xtc_dump/' | relative_url }}) | [33_confd/confd.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/33_confd/confd.c) |
| `xtc_env_get` | `xtc_base.h` | stable | XTC_3.0 | [xtc_env(3)]({{ '/reference/api/xtc_env/' | relative_url }}) | [snippet 05_sharp_edges.c](https://codeberg.org/gregburd/libxtc/src/branch/main/docs/_includes/snippets/05_sharp_edges.c) |
| `xtc_env_set` | `xtc_base.h` | stable | XTC_3.0 | [xtc_env(3)]({{ '/reference/api/xtc_env/' | relative_url }}) | [snippet 05_sharp_edges.c](https://codeberg.org/gregburd/libxtc/src/branch/main/docs/_includes/snippets/05_sharp_edges.c) |
| `xtc_err_errno` | `xtc_base.h` | stable | XTC_3.0 | [xtc_strerror(3)]({{ '/reference/api/xtc_strerror/' | relative_url }}) | [33_confd/confd.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/33_confd/confd.c) |
| `xtc_err_from_errno` | `xtc_base.h` | stable | XTC_3.0 | [xtc_strerror(3)]({{ '/reference/api/xtc_strerror/' | relative_url }}) | [06_sqlxtc/wal.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/06_sqlxtc/wal.c) |
| `xtc_err_is_timeout` | `xtc_base.h` | stable | XTC_3.0 | [xtc_strerror(3)]({{ '/reference/api/xtc_strerror/' | relative_url }}) | [22_drain/drain.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/22_drain/drain.c) |
| `xtc_exec_async` | `xtc_exec.h` | stable | XTC_3.0 | [xtc_exec(3)]({{ '/reference/api/xtc_exec/' | relative_url }}) | [23_quorum/quorum.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/23_quorum/quorum.c) |
| `xtc_exec_async_on` | `xtc_exec.h` | stable | XTC_3.0 | [xtc_exec(3)]({{ '/reference/api/xtc_exec/' | relative_url }}) | [23_quorum/quorum.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/23_quorum/quorum.c) |
| `xtc_exec_class_create` | `xtc_exec.h` | stable | XTC_3.0 | [xtc_exec(3)]({{ '/reference/api/xtc_exec/' | relative_url }}) | [03_supervised_app.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/03_supervised_app.c) |
| `xtc_exec_class_latency` | `xtc_exec.h` | stable | XTC_3.0 | [xtc_exec(3)]({{ '/reference/api/xtc_exec/' | relative_url }}) | [23_quorum/quorum.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/23_quorum/quorum.c) |
| `xtc_exec_class_runs` | `xtc_exec.h` | stable | XTC_3.0 | [xtc_exec(3)]({{ '/reference/api/xtc_exec/' | relative_url }}) | [23_quorum/quorum.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/23_quorum/quorum.c) |
| `xtc_exec_class_shares` | `xtc_exec.h` | stable | XTC_3.0 | [xtc_exec(3)]({{ '/reference/api/xtc_exec/' | relative_url }}) | [23_quorum/quorum.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/23_quorum/quorum.c) |
| `xtc_exec_class_vruntime` | `xtc_exec.h` | stable | XTC_3.0 | [xtc_exec(3)]({{ '/reference/api/xtc_exec/' | relative_url }}) | [23_quorum/quorum.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/23_quorum/quorum.c) |
| `xtc_exec_create` | `xtc_exec.h` | stable | XTC_3.0 | [xtc_exec(3)]({{ '/reference/api/xtc_exec/' | relative_url }}) | [06_sqlxtc/vexec.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/06_sqlxtc/vexec.c) |
| `xtc_exec_destroy` | `xtc_exec.h` | stable | XTC_3.0 | [xtc_exec(3)]({{ '/reference/api/xtc_exec/' | relative_url }}) | [06_sqlxtc/vexec.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/06_sqlxtc/vexec.c) |
| `xtc_exec_fini` | `xtc_exec.h` | stable | XTC_3.0 | [xtc_exec(3)]({{ '/reference/api/xtc_exec/' | relative_url }}) | deprecated: use xtc_exec_destroy |
| `xtc_exec_get_eager_rebalance` | `xtc_exec.h` | stable | XTC_3.0 | [xtc_exec(3)]({{ '/reference/api/xtc_exec/' | relative_url }}) | [23_quorum/quorum.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/23_quorum/quorum.c) |
| `xtc_exec_get_service_mode` | `xtc_exec.h` | stable | XTC_3.0 | [xtc_exec(3)]({{ '/reference/api/xtc_exec/' | relative_url }}) | [23_quorum/quorum.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/23_quorum/quorum.c) |
| `xtc_exec_get_steal_backoff` | `xtc_exec.h` | stable | XTC_3.0 | [xtc_exec(3)]({{ '/reference/api/xtc_exec/' | relative_url }}) | [23_quorum/quorum.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/23_quorum/quorum.c) |
| `xtc_exec_init` | `xtc_exec.h` | stable | XTC_3.0 | [xtc_exec(3)]({{ '/reference/api/xtc_exec/' | relative_url }}) | deprecated: use xtc_exec_create |
| `xtc_exec_loop` | `xtc_exec.h` | stable | XTC_3.0 | [xtc_exec(3)]({{ '/reference/api/xtc_exec/' | relative_url }}) | [05_rexis/main.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/05_rexis/main.c) |
| `xtc_exec_loop_id` | `xtc_exec.h` | stable | XTC_3.0 | [xtc_exec(3)]({{ '/reference/api/xtc_exec/' | relative_url }}) | [23_quorum/quorum.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/23_quorum/quorum.c) |
| `xtc_exec_loop_stats` | `xtc_exec.h` | stable | XTC_3.0 | [xtc_exec(3)]({{ '/reference/api/xtc_exec/' | relative_url }}) | [23_quorum/quorum.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/23_quorum/quorum.c) |
| `xtc_exec_n_loops` | `xtc_exec.h` | stable | XTC_3.0 | [xtc_exec(3)]({{ '/reference/api/xtc_exec/' | relative_url }}) | [05_rexis/main.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/05_rexis/main.c) |
| `xtc_exec_run` | `xtc_exec.h` | stable | XTC_3.0 | [xtc_exec(3)]({{ '/reference/api/xtc_exec/' | relative_url }}) | [06_sqlxtc/vexec.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/06_sqlxtc/vexec.c) |
| `xtc_exec_set_eager_rebalance` | `xtc_exec.h` | stable | XTC_3.0 | [xtc_exec(3)]({{ '/reference/api/xtc_exec/' | relative_url }}) | [23_quorum/quorum.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/23_quorum/quorum.c) |
| `xtc_exec_set_preempt` | `xtc_exec.h` | stable | XTC_3.0 | [xtc_exec(3)]({{ '/reference/api/xtc_exec/' | relative_url }}) | [23_quorum/quorum.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/23_quorum/quorum.c) |
| `xtc_exec_set_service_mode` | `xtc_exec.h` | stable | XTC_3.0 | [xtc_exec(3)]({{ '/reference/api/xtc_exec/' | relative_url }}) | [16_l2book/fibers.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/16_l2book/fibers.c) |
| `xtc_exec_set_stall_budget` | `xtc_exec.h` | stable | XTC_3.0 | [xtc_exec(3)]({{ '/reference/api/xtc_exec/' | relative_url }}) | [06_sqlxtc/main.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/06_sqlxtc/main.c) |
| `xtc_exec_set_steal_backoff` | `xtc_exec.h` | stable | XTC_3.0 | [xtc_exec(3)]({{ '/reference/api/xtc_exec/' | relative_url }}) | [23_quorum/quorum.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/23_quorum/quorum.c) |
| `xtc_exec_spawn` | `xtc_exec.h` | stable | XTC_3.0 | [xtc_exec(3)]({{ '/reference/api/xtc_exec/' | relative_url }}) | [23_quorum/quorum.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/23_quorum/quorum.c) |
| `xtc_exec_spawn_on` | `xtc_exec.h` | stable | XTC_3.0 | [xtc_exec(3)]({{ '/reference/api/xtc_exec/' | relative_url }}) | [06_sqlxtc/vexec.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/06_sqlxtc/vexec.c) |
| `xtc_exec_stop` | `xtc_exec.h` | stable | XTC_3.0 | [xtc_exec(3)]({{ '/reference/api/xtc_exec/' | relative_url }}) | [16_l2book/fibers.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/16_l2book/fibers.c) |
| `xtc_exit_pid` | `xtc_proc.h` | stable | XTC_3.0 | [xtc_proc(3)]({{ '/reference/api/xtc_proc/' | relative_url }}) | [06_sqlxtc/conn.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/06_sqlxtc/conn.c) |
| `xtc_exit_pid_deadline` | `xtc_proc.h` | stable | XTC_3.0 | [xtc_proc(3)]({{ '/reference/api/xtc_proc/' | relative_url }}) | deprecated: use xtc_exit_pid_timeout |
| `xtc_exit_pid_timeout` | `xtc_proc.h` | stable | XTC_3.0 | [xtc_proc(3)]({{ '/reference/api/xtc_proc/' | relative_url }}) | [24_sessions/sessions.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/24_sessions/sessions.c) |
| `xtc_exit_self` | `xtc_proc.h` | stable | XTC_3.0 | [xtc_proc(3)]({{ '/reference/api/xtc_proc/' | relative_url }}) | [09_pgmock/backend.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/09_pgmock/backend.c) |
| `xtc_fault_guard_install` | `xtc_recovery.h` | stable | XTC_3.0 | [xtc_proc(3)]({{ '/reference/api/xtc_proc/' | relative_url }}) | [24_sessions/sessions.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/24_sessions/sessions.c) |
| `xtc_free` | `xtc_base.h` | stable | XTC_3.0 | [xtc_free(3)]({{ '/reference/api/xtc_free/' | relative_url }}) | [02_proc_pingpong.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/02_proc_pingpong.c) |
| `xtc_fs_close` | `xtc_fs.h` | stable | XTC_3.0 | [xtc_fs(3)]({{ '/reference/api/xtc_fs/' | relative_url }}) | [06_sqlxtc/manifest.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/06_sqlxtc/manifest.c) |
| `xtc_fs_dio_align` | `xtc_fs.h` | stable | XTC_3.0 | [xtc_fs(3)]({{ '/reference/api/xtc_fs/' | relative_url }}) | [06_sqlxtc/wal.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/06_sqlxtc/wal.c) |
| `xtc_fs_dio_alloc` | `xtc_fs.h` | stable | XTC_3.0 | [xtc_fs(3)]({{ '/reference/api/xtc_fs/' | relative_url }}) | [25_pageio/pageio.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/25_pageio/pageio.c) |
| `xtc_fs_dio_free` | `xtc_fs.h` | stable | XTC_3.0 | [xtc_fs(3)]({{ '/reference/api/xtc_fs/' | relative_url }}) | [25_pageio/pageio.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/25_pageio/pageio.c) |
| `xtc_fs_dir_close` | `xtc_fs.h` | stable | XTC_3.0 | [xtc_fs(3)]({{ '/reference/api/xtc_fs/' | relative_url }}) | [06_sqlxtc/main.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/06_sqlxtc/main.c) |
| `xtc_fs_dir_next` | `xtc_fs.h` | stable | XTC_3.0 | [xtc_fs(3)]({{ '/reference/api/xtc_fs/' | relative_url }}) | [06_sqlxtc/main.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/06_sqlxtc/main.c) |
| `xtc_fs_dir_open` | `xtc_fs.h` | stable | XTC_3.0 | [xtc_fs(3)]({{ '/reference/api/xtc_fs/' | relative_url }}) | [06_sqlxtc/main.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/06_sqlxtc/main.c) |
| `xtc_fs_exists` | `xtc_fs.h` | stable | XTC_3.0 | [xtc_fs(3)]({{ '/reference/api/xtc_fs/' | relative_url }}) | [06_sqlxtc/xstore.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/06_sqlxtc/xstore.c) |
| `xtc_fs_fadvise` | `xtc_fs.h` | stable | XTC_3.0 | [xtc_fs(3)]({{ '/reference/api/xtc_fs/' | relative_url }}) | [06_sqlxtc/wal.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/06_sqlxtc/wal.c) |
| `xtc_fs_fdatasync` | `xtc_fs.h` | stable | XTC_3.0 | [xtc_fs(3)]({{ '/reference/api/xtc_fs/' | relative_url }}) | [25_pageio/pageio.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/25_pageio/pageio.c) |
| `xtc_fs_fsize` | `xtc_fs.h` | stable | XTC_3.0 | [xtc_fs(3)]({{ '/reference/api/xtc_fs/' | relative_url }}) | [06_sqlxtc/manifest.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/06_sqlxtc/manifest.c) |
| `xtc_fs_fstat` | `xtc_fs.h` | stable | XTC_3.0 | [xtc_fs(3)]({{ '/reference/api/xtc_fs/' | relative_url }}) | [25_pageio/pageio.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/25_pageio/pageio.c) |
| `xtc_fs_fsync` | `xtc_fs.h` | stable | XTC_3.0 | [xtc_fs(3)]({{ '/reference/api/xtc_fs/' | relative_url }}) | [06_sqlxtc/manifest.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/06_sqlxtc/manifest.c) |
| `xtc_fs_ftruncate` | `xtc_fs.h` | stable | XTC_3.0 | [xtc_fs(3)]({{ '/reference/api/xtc_fs/' | relative_url }}) | [25_pageio/pageio.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/25_pageio/pageio.c) |
| `xtc_fs_lstat` | `xtc_fs.h` | stable | XTC_3.0 | [xtc_fs(3)]({{ '/reference/api/xtc_fs/' | relative_url }}) | [26_spool/spool.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/26_spool/spool.c) |
| `xtc_fs_mkdir` | `xtc_fs.h` | stable | XTC_3.0 | [xtc_fs(3)]({{ '/reference/api/xtc_fs/' | relative_url }}) | [06_sqlxtc/xstore.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/06_sqlxtc/xstore.c) |
| `xtc_fs_mkdir_mode` | `xtc_fs.h` | stable | XTC_3.0 | [xtc_fs(3)]({{ '/reference/api/xtc_fs/' | relative_url }}) | [26_spool/spool.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/26_spool/spool.c) |
| `xtc_fs_mkstemp` | `xtc_fs.h` | stable | XTC_3.0 | [xtc_fs(3)]({{ '/reference/api/xtc_fs/' | relative_url }}) | [22_drain/drain.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/22_drain/drain.c) |
| `xtc_fs_open` | `xtc_fs.h` | stable | XTC_3.0 | [xtc_fs(3)]({{ '/reference/api/xtc_fs/' | relative_url }}) | [06_sqlxtc/manifest.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/06_sqlxtc/manifest.c) |
| `xtc_fs_pread` | `xtc_fs.h` | stable | XTC_3.0 | [xtc_fs(3)]({{ '/reference/api/xtc_fs/' | relative_url }}) | [06_sqlxtc/manifest.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/06_sqlxtc/manifest.c) |
| `xtc_fs_pwrite` | `xtc_fs.h` | stable | XTC_3.0 | [xtc_fs(3)]({{ '/reference/api/xtc_fs/' | relative_url }}) | [06_sqlxtc/manifest.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/06_sqlxtc/manifest.c) |
| `xtc_fs_rename` | `xtc_fs.h` | stable | XTC_3.0 | [xtc_fs(3)]({{ '/reference/api/xtc_fs/' | relative_url }}) | [06_sqlxtc/manifest.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/06_sqlxtc/manifest.c) |
| `xtc_fs_rmdir` | `xtc_fs.h` | stable | XTC_3.0 | [xtc_fs(3)]({{ '/reference/api/xtc_fs/' | relative_url }}) | [06_sqlxtc/main.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/06_sqlxtc/main.c) |
| `xtc_fs_set_direct` | `xtc_fs.h` | stable | XTC_3.0 | [xtc_fs(3)]({{ '/reference/api/xtc_fs/' | relative_url }}) | [06_sqlxtc/bufmgr.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/06_sqlxtc/bufmgr.c) |
| `xtc_fs_stat` | `xtc_fs.h` | stable | XTC_3.0 | [xtc_fs(3)]({{ '/reference/api/xtc_fs/' | relative_url }}) | [06_sqlxtc/engine.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/06_sqlxtc/engine.c) |
| `xtc_fs_sync_dir` | `xtc_fs.h` | stable | XTC_3.0 | [xtc_fs(3)]({{ '/reference/api/xtc_fs/' | relative_url }}) | [26_spool/spool.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/26_spool/spool.c) |
| `xtc_fs_tmpdir` | `xtc_fs.h` | stable | XTC_3.0 | [xtc_fs(3)]({{ '/reference/api/xtc_fs/' | relative_url }}) | [06_sqlxtc/main.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/06_sqlxtc/main.c) |
| `xtc_fs_unlink` | `xtc_fs.h` | stable | XTC_3.0 | [xtc_fs(3)]({{ '/reference/api/xtc_fs/' | relative_url }}) | [06_sqlxtc/main.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/06_sqlxtc/main.c) |
| `xtc_fs_watch_close` | `xtc_fs.h` | stable | XTC_3.0 | [xtc_fs(3)]({{ '/reference/api/xtc_fs/' | relative_url }}) | [26_spool/spool.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/26_spool/spool.c) |
| `xtc_fs_watch_open` | `xtc_fs.h` | stable | XTC_3.0 | [xtc_fs(3)]({{ '/reference/api/xtc_fs/' | relative_url }}) | [26_spool/spool.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/26_spool/spool.c) |
| `xtc_fs_watch_wait` | `xtc_fs.h` | stable | XTC_3.0 | [xtc_fs(3)]({{ '/reference/api/xtc_fs/' | relative_url }}) | [26_spool/spool.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/26_spool/spool.c) |
| `xtc_fsm_call` | `xtc_fsm.h` | stable | XTC_3.0 | [xtc_fsm(3)]({{ '/reference/api/xtc_fsm/' | relative_url }}) | [10_circuit_breaker.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/10_circuit_breaker.c) |
| `xtc_fsm_join` | `xtc_fsm.h` | stable | XTC_3.0 | [xtc_fsm(3)]({{ '/reference/api/xtc_fsm/' | relative_url }}) | [10_circuit_breaker.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/10_circuit_breaker.c) |
| `xtc_fsm_pid` | `xtc_fsm.h` | stable | XTC_3.0 | [xtc_fsm(3)]({{ '/reference/api/xtc_fsm/' | relative_url }}) | [10_circuit_breaker.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/10_circuit_breaker.c) |
| `xtc_fsm_reply` | `xtc_fsm.h` | stable | XTC_3.0 | [xtc_fsm(3)]({{ '/reference/api/xtc_fsm/' | relative_url }}) | [10_circuit_breaker.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/10_circuit_breaker.c) |
| `xtc_fsm_send` | `xtc_fsm.h` | stable | XTC_3.0 | [xtc_fsm(3)]({{ '/reference/api/xtc_fsm/' | relative_url }}) | [10_circuit_breaker.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/10_circuit_breaker.c) |
| `xtc_fsm_start` | `xtc_fsm.h` | stable | XTC_3.0 | [xtc_fsm(3)]({{ '/reference/api/xtc_fsm/' | relative_url }}) | [10_circuit_breaker.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/10_circuit_breaker.c) |
| `xtc_fsm_stop` | `xtc_fsm.h` | stable | XTC_3.0 | [xtc_fsm(3)]({{ '/reference/api/xtc_fsm/' | relative_url }}) | [10_circuit_breaker.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/10_circuit_breaker.c) |
| `xtc_future_await` | `xtc_future.h` | stable | XTC_3.0 | [xtc_future(3)]({{ '/reference/api/xtc_future/' | relative_url }}) | [23_quorum/quorum.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/23_quorum/quorum.c) |
| `xtc_future_create` | `xtc_future.h` | stable | XTC_3.0 | [xtc_future(3)]({{ '/reference/api/xtc_future/' | relative_url }}) | [13_gpu_batching/mandel.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/13_gpu_batching/mandel.c) |
| `xtc_future_map` | `xtc_future.h` | stable | XTC_3.0 | [xtc_future(3)]({{ '/reference/api/xtc_future/' | relative_url }}) | [23_quorum/quorum.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/23_quorum/quorum.c) |
| `xtc_future_new_pair` | `xtc_future.h` | stable | XTC_3.0 | [xtc_future(3)]({{ '/reference/api/xtc_future/' | relative_url }}) | deprecated: use xtc_future_create |
| `xtc_future_ready` | `xtc_future.h` | stable | XTC_3.0 | [xtc_future(3)]({{ '/reference/api/xtc_future/' | relative_url }}) | [23_quorum/quorum.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/23_quorum/quorum.c) |
| `xtc_future_then` | `xtc_future.h` | stable | XTC_3.0 | [xtc_future(3)]({{ '/reference/api/xtc_future/' | relative_url }}) | [23_quorum/quorum.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/23_quorum/quorum.c) |
| `xtc_future_wait` | `xtc_future.h` | stable | XTC_3.0 | [xtc_future(3)]({{ '/reference/api/xtc_future/' | relative_url }}) | [22_drain/drain.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/22_drain/drain.c) |
| `xtc_future_when_all` | `xtc_future.h` | stable | XTC_3.0 | [xtc_future(3)]({{ '/reference/api/xtc_future/' | relative_url }}) | [23_quorum/quorum.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/23_quorum/quorum.c) |
| `xtc_future_when_any` | `xtc_future.h` | stable | XTC_3.0 | [xtc_future(3)]({{ '/reference/api/xtc_future/' | relative_url }}) | [23_quorum/quorum.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/23_quorum/quorum.c) |
| `xtc_future_with_timeout` | `xtc_future.h` | stable | XTC_3.0 | [xtc_future(3)]({{ '/reference/api/xtc_future/' | relative_url }}) | [23_quorum/quorum.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/23_quorum/quorum.c) |
| `xtc_gate_close` | `xtc_sync.h` | stable | XTC_3.0 | [xtc_sync(3)]({{ '/reference/api/xtc_sync/' | relative_url }}) | deprecated: use xtc_gate_shutdown |
| `xtc_gate_count` | `xtc_sync.h` | stable | XTC_3.0 | [xtc_sync(3)]({{ '/reference/api/xtc_sync/' | relative_url }}) | [22_drain/drain.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/22_drain/drain.c) |
| `xtc_gate_create` | `xtc_sync.h` | stable | XTC_3.0 | [xtc_sync(3)]({{ '/reference/api/xtc_sync/' | relative_url }}) | [22_drain/drain.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/22_drain/drain.c) |
| `xtc_gate_destroy` | `xtc_sync.h` | stable | XTC_3.0 | [xtc_sync(3)]({{ '/reference/api/xtc_sync/' | relative_url }}) | [22_drain/drain.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/22_drain/drain.c) |
| `xtc_gate_drain` | `xtc_sync.h` | stable | XTC_3.0 | [xtc_sync(3)]({{ '/reference/api/xtc_sync/' | relative_url }}) | [22_drain/drain.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/22_drain/drain.c) |
| `xtc_gate_enter` | `xtc_sync.h` | stable | XTC_3.0 | [xtc_sync(3)]({{ '/reference/api/xtc_sync/' | relative_url }}) | [22_drain/drain.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/22_drain/drain.c) |
| `xtc_gate_leave` | `xtc_sync.h` | stable | XTC_3.0 | [xtc_sync(3)]({{ '/reference/api/xtc_sync/' | relative_url }}) | [22_drain/drain.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/22_drain/drain.c) |
| `xtc_gate_shutdown` | `xtc_sync.h` | stable | XTC_3.0 | [xtc_sync(3)]({{ '/reference/api/xtc_sync/' | relative_url }}) | [22_drain/drain.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/22_drain/drain.c) |
| `xtc_gauge_add` | `xtc_stats.h` | stable | XTC_3.0 | [xtc_stats(3)]({{ '/reference/api/xtc_stats/' | relative_url }}) | [34_observe/observe.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/34_observe/observe.c) |
| `xtc_gauge_create` | `xtc_stats.h` | stable | XTC_3.0 | [xtc_stats(3)]({{ '/reference/api/xtc_stats/' | relative_url }}) | [05_rexis/metrics.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/05_rexis/metrics.c) |
| `xtc_gauge_destroy` | `xtc_stats.h` | stable | XTC_3.0 | [xtc_stats(3)]({{ '/reference/api/xtc_stats/' | relative_url }}) | [34_observe/observe.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/34_observe/observe.c) |
| `xtc_gauge_read` | `xtc_stats.h` | stable | XTC_3.0 | [xtc_stats(3)]({{ '/reference/api/xtc_stats/' | relative_url }}) | [34_observe/observe.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/34_observe/observe.c) |
| `xtc_gauge_set` | `xtc_stats.h` | stable | XTC_3.0 | [xtc_stats(3)]({{ '/reference/api/xtc_stats/' | relative_url }}) | [05_rexis/metrics.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/05_rexis/metrics.c) |
| `xtc_hist_count` | `xtc_stats.h` | stable | XTC_3.0 | [xtc_stats(3)]({{ '/reference/api/xtc_stats/' | relative_url }}) | [snippet stats_timer_pattern.c](https://codeberg.org/gregburd/libxtc/src/branch/main/docs/_includes/snippets/stats_timer_pattern.c) |
| `xtc_hist_create` | `xtc_stats.h` | stable | XTC_3.0 | [xtc_stats(3)]({{ '/reference/api/xtc_stats/' | relative_url }}) | [05_rexis/metrics.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/05_rexis/metrics.c) |
| `xtc_hist_create_bounds` | `xtc_stats.h` | stable | XTC_3.0 | [xtc_stats(3)]({{ '/reference/api/xtc_stats/' | relative_url }}) | [snippet stats_prometheus.c](https://codeberg.org/gregburd/libxtc/src/branch/main/docs/_includes/snippets/stats_prometheus.c) |
| `xtc_hist_destroy` | `xtc_stats.h` | stable | XTC_3.0 | [xtc_stats(3)]({{ '/reference/api/xtc_stats/' | relative_url }}) | [snippet stats_prometheus.c](https://codeberg.org/gregburd/libxtc/src/branch/main/docs/_includes/snippets/stats_prometheus.c) |
| `xtc_hist_iterate` | `xtc_stats.h` | stable | XTC_3.0 | [xtc_stats(3)]({{ '/reference/api/xtc_stats/' | relative_url }}) | [34_observe/observe.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/34_observe/observe.c) |
| `xtc_hist_max` | `xtc_stats.h` | stable | XTC_3.0 | [xtc_stats(3)]({{ '/reference/api/xtc_stats/' | relative_url }}) | [06_sqlxtc/metrics.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/06_sqlxtc/metrics.c) |
| `xtc_hist_quantile` | `xtc_stats.h` | stable | XTC_3.0 | [xtc_stats(3)]({{ '/reference/api/xtc_stats/' | relative_url }}) | [05_rexis/cmd.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/05_rexis/cmd.c) |
| `xtc_hist_quantiles` | `xtc_stats.h` | stable | XTC_3.0 | [xtc_stats(3)]({{ '/reference/api/xtc_stats/' | relative_url }}) | [34_observe/observe.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/34_observe/observe.c) |
| `xtc_hist_record` | `xtc_stats.h` | stable | XTC_3.0 | [xtc_stats(3)]({{ '/reference/api/xtc_stats/' | relative_url }}) | [05_rexis/cmd.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/05_rexis/cmd.c) |
| `xtc_hist_record_value` | `xtc_stats.h` | stable | XTC_3.0 | [xtc_stats(3)]({{ '/reference/api/xtc_stats/' | relative_url }}) | [snippet stats_prometheus.c](https://codeberg.org/gregburd/libxtc/src/branch/main/docs/_includes/snippets/stats_prometheus.c) |
| `xtc_hist_set_scale` | `xtc_stats.h` | stable | XTC_3.0 | [xtc_stats(3)]({{ '/reference/api/xtc_stats/' | relative_url }}) | [snippet stats_prometheus.c](https://codeberg.org/gregburd/libxtc/src/branch/main/docs/_includes/snippets/stats_prometheus.c) |
| `xtc_hist_sum` | `xtc_stats.h` | stable | XTC_3.0 | [xtc_stats(3)]({{ '/reference/api/xtc_stats/' | relative_url }}) | [34_observe/observe.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/34_observe/observe.c) |
| `xtc_hlc_now` | `xtc_trace.h` | stable | XTC_3.0 | [xtc_trace(3)]({{ '/reference/api/xtc_trace/' | relative_url }}) | [34_observe/observe.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/34_observe/observe.c) |
| `xtc_hll_add` | `xtc_prob.h` | stable | XTC_3.0 | [xtc_prob(3)]({{ '/reference/api/xtc_prob/' | relative_url }}) | [18_clickstream/clickstream.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/18_clickstream/clickstream.c) |
| `xtc_hll_count` | `xtc_prob.h` | stable | XTC_3.0 | [xtc_prob(3)]({{ '/reference/api/xtc_prob/' | relative_url }}) | [18_clickstream/clickstream.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/18_clickstream/clickstream.c) |
| `xtc_hll_create` | `xtc_prob.h` | stable | XTC_3.0 | [xtc_prob(3)]({{ '/reference/api/xtc_prob/' | relative_url }}) | [18_clickstream/clickstream.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/18_clickstream/clickstream.c) |
| `xtc_hll_destroy` | `xtc_prob.h` | stable | XTC_3.0 | [xtc_prob(3)]({{ '/reference/api/xtc_prob/' | relative_url }}) | [18_clickstream/clickstream.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/18_clickstream/clickstream.c) |
| `xtc_hll_fini` | `xtc_prob.h` | stable | XTC_3.0 | [xtc_prob(3)]({{ '/reference/api/xtc_prob/' | relative_url }}) | deprecated: use xtc_hll_destroy |
| `xtc_hll_init` | `xtc_prob.h` | stable | XTC_3.0 | [xtc_prob(3)]({{ '/reference/api/xtc_prob/' | relative_url }}) | deprecated: use xtc_hll_create |
| `xtc_hll_merge` | `xtc_prob.h` | stable | XTC_3.0 | [xtc_prob(3)]({{ '/reference/api/xtc_prob/' | relative_url }}) | [18_clickstream/clickstream.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/18_clickstream/clickstream.c) |
| `xtc_inject_attach` | `xtc_inject.h` | experimental | XTC_3.0 | [xtc_inject(3)]({{ '/reference/api/xtc_inject/' | relative_url }}) | [35_kvlog/inject.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/35_kvlog/inject.c) |
| `xtc_inject_attach_wait` | `xtc_inject.h` | experimental | XTC_3.0 | [xtc_inject(3)]({{ '/reference/api/xtc_inject/' | relative_url }}) | [35_kvlog/inject.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/35_kvlog/inject.c) |
| `xtc_inject_check` | `xtc_inject.h` | experimental | XTC_3.0 | [xtc_inject(3)]({{ '/reference/api/xtc_inject/' | relative_url }}) | [35_kvlog/inject.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/35_kvlog/inject.c) |
| `xtc_inject_detach` | `xtc_inject.h` | experimental | XTC_3.0 | [xtc_inject(3)]({{ '/reference/api/xtc_inject/' | relative_url }}) | [35_kvlog/inject.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/35_kvlog/inject.c) |
| `xtc_inject_n_attached` | `xtc_inject.h` | experimental | XTC_3.0 | [xtc_inject(3)]({{ '/reference/api/xtc_inject/' | relative_url }}) | [35_kvlog/inject.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/35_kvlog/inject.c) |
| `xtc_inject_trigger` | `xtc_inject.h` | experimental | XTC_3.0 | [xtc_inject(3)]({{ '/reference/api/xtc_inject/' | relative_url }}) | [35_kvlog/kvlog.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/35_kvlog/kvlog.c) |
| `xtc_inject_wakeup` | `xtc_inject.h` | experimental | XTC_3.0 | [xtc_inject(3)]({{ '/reference/api/xtc_inject/' | relative_url }}) | [35_kvlog/inject.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/35_kvlog/inject.c) |
| `xtc_inspect_loops` | `xtc_inspect.h` | stable | XTC_3.0 | [xtc_inspect(3)]({{ '/reference/api/xtc_inspect/' | relative_url }}) | [34_observe/observe.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/34_observe/observe.c) |
| `xtc_inspect_pars` | `xtc_par.h` | experimental | XTC_3.0 | [xtc_par(3)]({{ '/reference/api/xtc_par/' | relative_url }}) | [34_observe/observe.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/34_observe/observe.c) |
| `xtc_inspect_procs` | `xtc_inspect.h` | stable | XTC_3.0 | [xtc_inspect(3)]({{ '/reference/api/xtc_inspect/' | relative_url }}) | [06_sqlxtc/admin.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/06_sqlxtc/admin.c) |
| `xtc_io_aio_submit` | `xtc_io.h` | stable | XTC_3.0 | [xtc_io(3)]({{ '/reference/api/xtc_io/' | relative_url }}) | [32_relay/relay.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/32_relay/relay.c) |
| `xtc_io_backend_name` | `xtc_io.h` | stable | XTC_3.0 | [xtc_io(3)]({{ '/reference/api/xtc_io/' | relative_url }}) | [06_sqlxtc/wal.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/06_sqlxtc/wal.c) |
| `xtc_io_create` | `xtc_io.h` | stable | XTC_3.0 | [xtc_io(3)]({{ '/reference/api/xtc_io/' | relative_url }}) | [32_relay/relay.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/32_relay/relay.c) |
| `xtc_io_del_fd` | `xtc_io.h` | stable | XTC_3.0 | [xtc_io(3)]({{ '/reference/api/xtc_io/' | relative_url }}) | [32_relay/relay.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/32_relay/relay.c) |
| `xtc_io_destroy` | `xtc_io.h` | stable | XTC_3.0 | [xtc_io(3)]({{ '/reference/api/xtc_io/' | relative_url }}) | [32_relay/relay.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/32_relay/relay.c) |
| `xtc_io_fini` | `xtc_io.h` | stable | XTC_3.0 | [xtc_io(3)]({{ '/reference/api/xtc_io/' | relative_url }}) | deprecated: use xtc_io_destroy |
| `xtc_io_init` | `xtc_io.h` | stable | XTC_3.0 | [xtc_io(3)]({{ '/reference/api/xtc_io/' | relative_url }}) | deprecated: use xtc_io_create |
| `xtc_io_mod_fd` | `xtc_io.h` | stable | XTC_3.0 | [xtc_io(3)]({{ '/reference/api/xtc_io/' | relative_url }}) | [32_relay/relay.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/32_relay/relay.c) |
| `xtc_io_poll` | `xtc_io.h` | stable | XTC_3.0 | [xtc_io(3)]({{ '/reference/api/xtc_io/' | relative_url }}) | [32_relay/relay.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/32_relay/relay.c) |
| `xtc_io_reg_fd` | `xtc_io.h` | stable | XTC_3.0 | [xtc_io(3)]({{ '/reference/api/xtc_io/' | relative_url }}) | [32_relay/relay.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/32_relay/relay.c) |
| `xtc_io_set_iowq_max_workers` | `xtc_io.h` | stable | XTC_3.0 | [xtc_runtime(3)]({{ '/reference/api/xtc_runtime/' | relative_url }}) | deprecated: use xtc_runtime_set_iowq_workers |
| `xtc_io_wakeup` | `xtc_io.h` | stable | XTC_3.0 | [xtc_io(3)]({{ '/reference/api/xtc_io/' | relative_url }}) | [32_relay/relay.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/32_relay/relay.c) |
| `xtc_iosched_create` | `xtc_iosched.h` | experimental | XTC_3.0 | [xtc_iosched(3)]({{ '/reference/api/xtc_iosched/' | relative_url }}) | [25_pageio/pageio.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/25_pageio/pageio.c) |
| `xtc_iosched_destroy` | `xtc_iosched.h` | experimental | XTC_3.0 | [xtc_iosched(3)]({{ '/reference/api/xtc_iosched/' | relative_url }}) | [25_pageio/pageio.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/25_pageio/pageio.c) |
| `xtc_iosched_flush` | `xtc_iosched.h` | experimental | XTC_3.0 | [xtc_iosched(3)]({{ '/reference/api/xtc_iosched/' | relative_url }}) | [25_pageio/pageio.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/25_pageio/pageio.c) |
| `xtc_iosched_get_stats` | `xtc_iosched.h` | experimental | XTC_3.0 | [xtc_iosched(3)]({{ '/reference/api/xtc_iosched/' | relative_url }}) | [25_pageio/pageio.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/25_pageio/pageio.c) |
| `xtc_iosched_write` | `xtc_iosched.h` | experimental | XTC_3.0 | [xtc_iosched(3)]({{ '/reference/api/xtc_iosched/' | relative_url }}) | [25_pageio/pageio.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/25_pageio/pageio.c) |
| `xtc_launch` | `xtc_launch.h` | stable | XTC_3.0 | [xtc_launch(3)]({{ '/reference/api/xtc_launch/' | relative_url }}) | [22_drain/drain.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/22_drain/drain.c) |
| `xtc_link` | `xtc_proc.h` | stable | XTC_3.0 | [xtc_proc(3)]({{ '/reference/api/xtc_proc/' | relative_url }}) | [24_sessions/sessions.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/24_sessions/sessions.c) |
| `xtc_lock_downgrade` | `xtc_lockmgr.h` | stable | XTC_3.0 | [xtc_lockmgr(3)]({{ '/reference/api/xtc_lockmgr/' | relative_url }}) | [28_inventory/inventory.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/28_inventory/inventory.c) |
| `xtc_lock_get` | `xtc_lockmgr.h` | stable | XTC_3.0 | [xtc_lockmgr(3)]({{ '/reference/api/xtc_lockmgr/' | relative_url }}) | [04_lockmgr_demo.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/04_lockmgr_demo.c) |
| `xtc_lock_put` | `xtc_lockmgr.h` | stable | XTC_3.0 | [xtc_lockmgr(3)]({{ '/reference/api/xtc_lockmgr/' | relative_url }}) | [04_lockmgr_demo.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/04_lockmgr_demo.c) |
| `xtc_lock_release_all` | `xtc_lockmgr.h` | stable | XTC_3.0 | [xtc_lockmgr(3)]({{ '/reference/api/xtc_lockmgr/' | relative_url }}) | [24_sessions/sessions.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/24_sessions/sessions.c) |
| `xtc_lock_upgrade` | `xtc_lockmgr.h` | stable | XTC_3.0 | [xtc_lockmgr(3)]({{ '/reference/api/xtc_lockmgr/' | relative_url }}) | [28_inventory/inventory.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/28_inventory/inventory.c) |
| `xtc_lock_vec` | `xtc_lockmgr.h` | stable | XTC_3.0 | [xtc_lockmgr(3)]({{ '/reference/api/xtc_lockmgr/' | relative_url }}) | [28_inventory/inventory.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/28_inventory/inventory.c) |
| `xtc_lockmgr_check_deadlocks` | `xtc_lockmgr.h` | stable | XTC_3.0 | [xtc_lockmgr(3)]({{ '/reference/api/xtc_lockmgr/' | relative_url }}) | [28_inventory/inventory.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/28_inventory/inventory.c) |
| `xtc_lockmgr_create` | `xtc_lockmgr.h` | stable | XTC_3.0 | [xtc_lockmgr(3)]({{ '/reference/api/xtc_lockmgr/' | relative_url }}) | [04_lockmgr_demo.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/04_lockmgr_demo.c) |
| `xtc_lockmgr_destroy` | `xtc_lockmgr.h` | stable | XTC_3.0 | [xtc_lockmgr(3)]({{ '/reference/api/xtc_lockmgr/' | relative_url }}) | [04_lockmgr_demo.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/04_lockmgr_demo.c) |
| `xtc_lockmgr_failchk` | `xtc_lockmgr.h` | stable | XTC_3.0 | [xtc_lockmgr(3)]({{ '/reference/api/xtc_lockmgr/' | relative_url }}) | [28_inventory/inventory.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/28_inventory/inventory.c) |
| `xtc_lockmgr_id` | `xtc_lockmgr.h` | stable | XTC_3.0 | [xtc_lockmgr(3)]({{ '/reference/api/xtc_lockmgr/' | relative_url }}) | [04_lockmgr_demo.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/04_lockmgr_demo.c) |
| `xtc_lockmgr_id_free` | `xtc_lockmgr.h` | stable | XTC_3.0 | [xtc_lockmgr(3)]({{ '/reference/api/xtc_lockmgr/' | relative_url }}) | [04_lockmgr_demo.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/04_lockmgr_demo.c) |
| `xtc_lockmgr_id_set_timeout` | `xtc_lockmgr.h` | stable | XTC_3.0 | [xtc_lockmgr(3)]({{ '/reference/api/xtc_lockmgr/' | relative_url }}) | [28_inventory/inventory.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/28_inventory/inventory.c) |
| `xtc_lockmgr_n_held` | `xtc_lockmgr.h` | stable | XTC_3.0 | [xtc_lockmgr(3)]({{ '/reference/api/xtc_lockmgr/' | relative_url }}) | [24_sessions/sessions.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/24_sessions/sessions.c) |
| `xtc_lockmgr_n_waiting` | `xtc_lockmgr.h` | stable | XTC_3.0 | [xtc_lockmgr(3)]({{ '/reference/api/xtc_lockmgr/' | relative_url }}) | [28_inventory/inventory.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/28_inventory/inventory.c) |
| `xtc_lockmgr_stat` | `xtc_lockmgr.h` | stable | XTC_3.0 | [xtc_lockmgr(3)]({{ '/reference/api/xtc_lockmgr/' | relative_url }}) | [04_lockmgr_demo.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/04_lockmgr_demo.c) |
| `xtc_log_create` | `xtc_log.h` | stable | XTC_3.0 | [xtc_log(3)]({{ '/reference/api/xtc_log/' | relative_url }}) | [05_rexis/main.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/05_rexis/main.c) |
| `xtc_log_default` | `xtc_log.h` | stable | XTC_3.0 | [xtc_log(3)]({{ '/reference/api/xtc_log/' | relative_url }}) | [06_sqlxtc/metrics.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/06_sqlxtc/metrics.c) |
| `xtc_log_destroy` | `xtc_log.h` | stable | XTC_3.0 | [xtc_log(3)]({{ '/reference/api/xtc_log/' | relative_url }}) | [05_rexis/main.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/05_rexis/main.c) |
| `xtc_log_drain` | `xtc_log.h` | stable | XTC_3.0 | [xtc_log(3)]({{ '/reference/api/xtc_log/' | relative_url }}) | [05_rexis/main.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/05_rexis/main.c) |
| `xtc_log_drop_count` | `xtc_log.h` | stable | XTC_3.0 | [xtc_log(3)]({{ '/reference/api/xtc_log/' | relative_url }}) | [33_confd/confd.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/33_confd/confd.c) |
| `xtc_log_set_default` | `xtc_log.h` | stable | XTC_3.0 | [xtc_log(3)]({{ '/reference/api/xtc_log/' | relative_url }}) | [05_rexis/main.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/05_rexis/main.c) |
| `xtc_log_set_floor` | `xtc_log.h` | stable | XTC_3.0 | [xtc_log(3)]({{ '/reference/api/xtc_log/' | relative_url }}) | [33_confd/confd.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/33_confd/confd.c) |
| `xtc_log_swap_default` | `xtc_log.h` | stable | XTC_3.0 | [xtc_log(3)]({{ '/reference/api/xtc_log/' | relative_url }}) | [33_confd/confd.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/33_confd/confd.c) |
| `xtc_log_vwrite` | `xtc_log.h` | stable | XTC_3.0 | [xtc_log(3)]({{ '/reference/api/xtc_log/' | relative_url }}) | [06_sqlxtc/xstore.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/06_sqlxtc/xstore.c) |
| `xtc_log_write` | `xtc_log.h` | stable | XTC_3.0 | [xtc_log(3)]({{ '/reference/api/xtc_log/' | relative_url }}) | [snippet 20_logf.c](https://codeberg.org/gregburd/libxtc/src/branch/main/docs/_includes/snippets/20_logf.c) |
| `xtc_logf_impl` | `xtc_log.h` | stable | XTC_3.0 | [xtc_log(3)]({{ '/reference/api/xtc_log/' | relative_url }}) |  |
| `xtc_loop_create` | `xtc_loop.h` | stable | XTC_3.0 | [xtc_loop(3)]({{ '/reference/api/xtc_loop/' | relative_url }}) | [01_hello_async.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/01_hello_async.c) |
| `xtc_loop_destroy` | `xtc_loop.h` | stable | XTC_3.0 | [xtc_loop(3)]({{ '/reference/api/xtc_loop/' | relative_url }}) | [01_hello_async.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/01_hello_async.c) |
| `xtc_loop_fini` | `xtc_loop.h` | stable | XTC_3.0 | [xtc_loop(3)]({{ '/reference/api/xtc_loop/' | relative_url }}) | deprecated: use xtc_loop_destroy |
| `xtc_loop_get_aio_offload` | `xtc_loop.h` | stable | XTC_3.0 | [xtc_loop(3)]({{ '/reference/api/xtc_loop/' | relative_url }}) | [36_compute/offload.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/36_compute/offload.c) |
| `xtc_loop_get_iowq_workers` | `xtc_loop.h` | stable | XTC_3.0 | [xtc_loop(3)]({{ '/reference/api/xtc_loop/' | relative_url }}) | [36_compute/offload.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/36_compute/offload.c) |
| `xtc_loop_get_yield_budget` | `xtc_async.h` | stable | XTC_3.0 | [xtc_async(3)]({{ '/reference/api/xtc_async/' | relative_url }}) | [23_quorum/quorum.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/23_quorum/quorum.c) |
| `xtc_loop_init` | `xtc_loop.h` | stable | XTC_3.0 | [xtc_loop(3)]({{ '/reference/api/xtc_loop/' | relative_url }}) | deprecated: use xtc_loop_create |
| `xtc_loop_res` | `xtc_loop.h` | stable | XTC_3.0 | [xtc_loop(3)]({{ '/reference/api/xtc_loop/' | relative_url }}) | [05_rexis/main.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/05_rexis/main.c) |
| `xtc_loop_run` | `xtc_loop.h` | stable | XTC_3.0 | [xtc_loop(3)]({{ '/reference/api/xtc_loop/' | relative_url }}) | [01_hello_async.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/01_hello_async.c) |
| `xtc_loop_set_aio_offload` | `xtc_loop.h` | stable | XTC_3.0 | [xtc_loop(3)]({{ '/reference/api/xtc_loop/' | relative_url }}) | [36_compute/offload.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/36_compute/offload.c) |
| `xtc_loop_set_iowq_workers` | `xtc_loop.h` | stable | XTC_3.0 | [xtc_loop(3)]({{ '/reference/api/xtc_loop/' | relative_url }}) | [36_compute/offload.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/36_compute/offload.c) |
| `xtc_loop_set_stall_budget` | `xtc_exec.h` | stable | XTC_3.0 | [xtc_exec(3)]({{ '/reference/api/xtc_exec/' | relative_url }}) | [03_supervised_app.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/03_supervised_app.c) |
| `xtc_loop_set_stall_cb` | `xtc_exec.h` | stable | XTC_3.0 | [xtc_exec(3)]({{ '/reference/api/xtc_exec/' | relative_url }}) | [23_quorum/quorum.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/23_quorum/quorum.c) |
| `xtc_loop_set_yield_budget` | `xtc_async.h` | stable | XTC_3.0 | [xtc_async(3)]({{ '/reference/api/xtc_async/' | relative_url }}) | [23_quorum/quorum.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/23_quorum/quorum.c) |
| `xtc_loop_stall_count` | `xtc_exec.h` | stable | XTC_3.0 | [xtc_exec(3)]({{ '/reference/api/xtc_exec/' | relative_url }}) | [23_quorum/quorum.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/23_quorum/quorum.c) |
| `xtc_loop_stop` | `xtc_loop.h` | stable | XTC_3.0 | [xtc_loop(3)]({{ '/reference/api/xtc_loop/' | relative_url }}) | [04_lockmgr_demo.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/04_lockmgr_demo.c) |
| `xtc_loop_wake` | `xtc_loop.h` | stable | XTC_3.0 | [xtc_loop(3)]({{ '/reference/api/xtc_loop/' | relative_url }}) | [24_sessions/sessions.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/24_sessions/sessions.c) |
| `xtc_lrlock_apply_op` | `xtc_lrlock.h` | stable | XTC_3.0 | [xtc_lrlock(3)]({{ '/reference/api/xtc_lrlock/' | relative_url }}) | [28_inventory/inventory.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/28_inventory/inventory.c) |
| `xtc_lrlock_create` | `xtc_lrlock.h` | stable | XTC_3.0 | [xtc_lrlock(3)]({{ '/reference/api/xtc_lrlock/' | relative_url }}) | [06_sqlxtc/db.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/06_sqlxtc/db.c) |
| `xtc_lrlock_create_ex` | `xtc_lrlock.h` | stable | XTC_3.0 | [xtc_lrlock(3)]({{ '/reference/api/xtc_lrlock/' | relative_url }}) | [05_rexis/db.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/05_rexis/db.c) |
| `xtc_lrlock_destroy` | `xtc_lrlock.h` | stable | XTC_3.0 | [xtc_lrlock(3)]({{ '/reference/api/xtc_lrlock/' | relative_url }}) | [05_rexis/db.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/05_rexis/db.c) |
| `xtc_lrlock_mark_ready` | `xtc_lrlock.h` | stable | XTC_3.0 | [xtc_lrlock(3)]({{ '/reference/api/xtc_lrlock/' | relative_url }}) | [05_rexis/db.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/05_rexis/db.c) |
| `xtc_lrlock_publish` | `xtc_lrlock.h` | stable | XTC_3.0 | [xtc_lrlock(3)]({{ '/reference/api/xtc_lrlock/' | relative_url }}) | [28_inventory/inventory.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/28_inventory/inventory.c) |
| `xtc_lrlock_publish_full_sync` | `xtc_lrlock.h` | stable | XTC_3.0 | [xtc_lrlock(3)]({{ '/reference/api/xtc_lrlock/' | relative_url }}) | [05_rexis/db.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/05_rexis/db.c) |
| `xtc_lrlock_read_begin` | `xtc_lrlock.h` | stable | XTC_3.0 | [xtc_lrlock(3)]({{ '/reference/api/xtc_lrlock/' | relative_url }}) | [05_rexis/db.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/05_rexis/db.c) |
| `xtc_lrlock_read_data` | `xtc_lrlock.h` | stable | XTC_3.0 | [xtc_lrlock(3)]({{ '/reference/api/xtc_lrlock/' | relative_url }}) | [05_rexis/db.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/05_rexis/db.c) |
| `xtc_lrlock_read_end` | `xtc_lrlock.h` | stable | XTC_3.0 | [xtc_lrlock(3)]({{ '/reference/api/xtc_lrlock/' | relative_url }}) | [05_rexis/db.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/05_rexis/db.c) |
| `xtc_lrlock_write_begin` | `xtc_lrlock.h` | stable | XTC_3.0 | [xtc_lrlock(3)]({{ '/reference/api/xtc_lrlock/' | relative_url }}) | [05_rexis/db.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/05_rexis/db.c) |
| `xtc_lrlock_write_data` | `xtc_lrlock.h` | stable | XTC_3.0 | [xtc_lrlock(3)]({{ '/reference/api/xtc_lrlock/' | relative_url }}) | [05_rexis/db.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/05_rexis/db.c) |
| `xtc_lrlock_write_end` | `xtc_lrlock.h` | stable | XTC_3.0 | [xtc_lrlock(3)]({{ '/reference/api/xtc_lrlock/' | relative_url }}) | [05_rexis/db.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/05_rexis/db.c) |
| `xtc_lwlock_acquire` | `xtc_lwlock.h` | stable | XTC_3.0 | [xtc_lwlock(3)]({{ '/reference/api/xtc_lwlock/' | relative_url }}) | [28_inventory/inventory.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/28_inventory/inventory.c) |
| `xtc_lwlock_acquire_cond` | `xtc_lwlock.h` | stable | XTC_3.0 | [xtc_lwlock(3)]({{ '/reference/api/xtc_lwlock/' | relative_url }}) | [28_inventory/inventory.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/28_inventory/inventory.c) |
| `xtc_lwlock_destroy` | `xtc_lwlock.h` | stable | XTC_3.0 | [xtc_lwlock(3)]({{ '/reference/api/xtc_lwlock/' | relative_url }}) | [28_inventory/inventory.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/28_inventory/inventory.c) |
| `xtc_lwlock_held_by_me` | `xtc_lwlock.h` | stable | XTC_3.0 | [xtc_lwlock(3)]({{ '/reference/api/xtc_lwlock/' | relative_url }}) | [28_inventory/inventory.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/28_inventory/inventory.c) |
| `xtc_lwlock_held_by_me_in_mode` | `xtc_lwlock.h` | stable | XTC_3.0 | [xtc_lwlock(3)]({{ '/reference/api/xtc_lwlock/' | relative_url }}) | [28_inventory/inventory.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/28_inventory/inventory.c) |
| `xtc_lwlock_init` | `xtc_lwlock.h` | stable | XTC_3.0 | [xtc_lwlock(3)]({{ '/reference/api/xtc_lwlock/' | relative_url }}) | [28_inventory/inventory.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/28_inventory/inventory.c) |
| `xtc_lwlock_release` | `xtc_lwlock.h` | stable | XTC_3.0 | [xtc_lwlock(3)]({{ '/reference/api/xtc_lwlock/' | relative_url }}) | [28_inventory/inventory.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/28_inventory/inventory.c) |
| `xtc_lwlock_track_enable` | `xtc_lwlock.h` | stable | XTC_3.0 | [xtc_lwlock(3)]({{ '/reference/api/xtc_lwlock/' | relative_url }}) | [28_inventory/inventory.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/28_inventory/inventory.c) |
| `xtc_lwlock_track_reset` | `xtc_lwlock.h` | stable | XTC_3.0 | [xtc_lwlock(3)]({{ '/reference/api/xtc_lwlock/' | relative_url }}) | [28_inventory/inventory.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/28_inventory/inventory.c) |
| `xtc_lwlock_track_set_handler` | `xtc_lwlock.h` | stable | XTC_3.0 | [xtc_lwlock(3)]({{ '/reference/api/xtc_lwlock/' | relative_url }}) | [28_inventory/inventory.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/28_inventory/inventory.c) |
| `xtc_lwlock_track_violations` | `xtc_lwlock.h` | stable | XTC_3.0 | [xtc_lwlock(3)]({{ '/reference/api/xtc_lwlock/' | relative_url }}) | [28_inventory/inventory.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/28_inventory/inventory.c) |
| `xtc_lwlock_try_acquire` | `xtc_lwlock.h` | stable | XTC_3.0 | [xtc_lwlock(3)]({{ '/reference/api/xtc_lwlock/' | relative_url }}) | [28_inventory/inventory.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/28_inventory/inventory.c) |
| `xtc_malloc` | `xtc_base.h` | stable | XTC_3.0 | [xtc_free(3)]({{ '/reference/api/xtc_free/' | relative_url }}) | [05_rexis/cmd.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/05_rexis/cmd.c) |
| `xtc_mask_enter` | `xtc_proc.h` | stable | XTC_3.0 | [xtc_proc(3)]({{ '/reference/api/xtc_proc/' | relative_url }}) | [06_sqlxtc/bufmgr.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/06_sqlxtc/bufmgr.c) |
| `xtc_mask_leave` | `xtc_proc.h` | stable | XTC_3.0 | [xtc_proc(3)]({{ '/reference/api/xtc_proc/' | relative_url }}) | [06_sqlxtc/bufmgr.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/06_sqlxtc/bufmgr.c) |
| `xtc_mctx_alloc` | `xtc_mctx.h` | stable | XTC_3.0 | [xtc_mctx(3)]({{ '/reference/api/xtc_mctx/' | relative_url }}) | [24_sessions/sessions.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/24_sessions/sessions.c) |
| `xtc_mctx_calloc` | `xtc_mctx.h` | stable | XTC_3.0 | [xtc_mctx(3)]({{ '/reference/api/xtc_mctx/' | relative_url }}) | [27_tenants/tenants.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/27_tenants/tenants.c) |
| `xtc_mctx_create` | `xtc_mctx.h` | stable | XTC_3.0 | [xtc_mctx(3)]({{ '/reference/api/xtc_mctx/' | relative_url }}) | [27_tenants/tenants.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/27_tenants/tenants.c) |
| `xtc_mctx_destroy` | `xtc_mctx.h` | stable | XTC_3.0 | [xtc_mctx(3)]({{ '/reference/api/xtc_mctx/' | relative_url }}) | [27_tenants/tenants.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/27_tenants/tenants.c) |
| `xtc_mctx_free` | `xtc_mctx.h` | stable | XTC_3.0 | [xtc_mctx(3)]({{ '/reference/api/xtc_mctx/' | relative_url }}) | [27_tenants/tenants.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/27_tenants/tenants.c) |
| `xtc_mctx_name` | `xtc_mctx.h` | stable | XTC_3.0 | [xtc_mctx(3)]({{ '/reference/api/xtc_mctx/' | relative_url }}) | [27_tenants/tenants.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/27_tenants/tenants.c) |
| `xtc_mctx_register_cleanup` | `xtc_mctx.h` | stable | XTC_3.0 | [xtc_mctx(3)]({{ '/reference/api/xtc_mctx/' | relative_url }}) | [27_tenants/tenants.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/27_tenants/tenants.c) |
| `xtc_mctx_reset` | `xtc_mctx.h` | stable | XTC_3.0 | [xtc_mctx(3)]({{ '/reference/api/xtc_mctx/' | relative_url }}) | [27_tenants/tenants.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/27_tenants/tenants.c) |
| `xtc_mctx_strdup` | `xtc_mctx.h` | stable | XTC_3.0 | [xtc_mctx(3)]({{ '/reference/api/xtc_mctx/' | relative_url }}) | [27_tenants/tenants.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/27_tenants/tenants.c) |
| `xtc_mctx_total_bytes` | `xtc_mctx.h` | stable | XTC_3.0 | [xtc_mctx(3)]({{ '/reference/api/xtc_mctx/' | relative_url }}) | [27_tenants/tenants.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/27_tenants/tenants.c) |
| `xtc_mctx_total_chunks` | `xtc_mctx.h` | stable | XTC_3.0 | [xtc_mctx(3)]({{ '/reference/api/xtc_mctx/' | relative_url }}) | [27_tenants/tenants.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/27_tenants/tenants.c) |
| `xtc_mem_avail` | `xtc_base.h` | stable | XTC_3.0 | [xtc_free(3)]({{ '/reference/api/xtc_free/' | relative_url }}) | [33_confd/confd.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/33_confd/confd.c) |
| `xtc_mem_map` | `xtc_mem.h` | experimental | XTC_3.0 | [xtc_mem(3)]({{ '/reference/api/xtc_mem/' | relative_url }}) | [06_sqlxtc/bufmgr.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/06_sqlxtc/bufmgr.c) |
| `xtc_mem_max` | `xtc_base.h` | stable | XTC_3.0 | [xtc_free(3)]({{ '/reference/api/xtc_free/' | relative_url }}) | [06_sqlxtc/engine.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/06_sqlxtc/engine.c) |
| `xtc_mem_unmap` | `xtc_mem.h` | experimental | XTC_3.0 | [xtc_mem(3)]({{ '/reference/api/xtc_mem/' | relative_url }}) | [06_sqlxtc/bufmgr.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/06_sqlxtc/bufmgr.c) |
| `xtc_metric_family_counter` | `xtc_stats.h` | stable | XTC_3.0 | [xtc_stats(3)]({{ '/reference/api/xtc_stats/' | relative_url }}) | [snippet stats_family.c](https://codeberg.org/gregburd/libxtc/src/branch/main/docs/_includes/snippets/stats_family.c) |
| `xtc_metric_family_create` | `xtc_stats.h` | stable | XTC_3.0 | [xtc_stats(3)]({{ '/reference/api/xtc_stats/' | relative_url }}) | [34_observe/observe.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/34_observe/observe.c) |
| `xtc_metric_family_destroy` | `xtc_stats.h` | stable | XTC_3.0 | [xtc_stats(3)]({{ '/reference/api/xtc_stats/' | relative_url }}) | [34_observe/observe.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/34_observe/observe.c) |
| `xtc_metric_family_gauge` | `xtc_stats.h` | stable | XTC_3.0 | [xtc_stats(3)]({{ '/reference/api/xtc_stats/' | relative_url }}) | [34_observe/observe.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/34_observe/observe.c) |
| `xtc_metric_family_hist` | `xtc_stats.h` | stable | XTC_3.0 | [xtc_stats(3)]({{ '/reference/api/xtc_stats/' | relative_url }}) | [34_observe/observe.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/34_observe/observe.c) |
| `xtc_metric_family_refused` | `xtc_stats.h` | stable | XTC_3.0 | [xtc_stats(3)]({{ '/reference/api/xtc_stats/' | relative_url }}) | [snippet stats_family.c](https://codeberg.org/gregburd/libxtc/src/branch/main/docs/_includes/snippets/stats_family.c) |
| `xtc_metrics_dump_prometheus` | `xtc_stats.h` | stable | XTC_3.0 | [xtc_stats(3)]({{ '/reference/api/xtc_stats/' | relative_url }}) | [05_rexis/metrics.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/05_rexis/metrics.c) |
| `xtc_metrics_iterate` | `xtc_stats.h` | stable | XTC_3.0 | [xtc_stats(3)]({{ '/reference/api/xtc_stats/' | relative_url }}) | [34_observe/observe.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/34_observe/observe.c) |
| `xtc_metrics_set_help` | `xtc_stats.h` | stable | XTC_3.0 | [xtc_stats(3)]({{ '/reference/api/xtc_stats/' | relative_url }}) | [snippet stats_prometheus.c](https://codeberg.org/gregburd/libxtc/src/branch/main/docs/_includes/snippets/stats_prometheus.c) |
| `xtc_metrics_set_scale` | `xtc_stats.h` | stable | XTC_3.0 | [xtc_stats(3)]({{ '/reference/api/xtc_stats/' | relative_url }}) | [snippet stats_prometheus.c](https://codeberg.org/gregburd/libxtc/src/branch/main/docs/_includes/snippets/stats_prometheus.c) |
| `xtc_metrics_write_prometheus` | `xtc_stats.h` | stable | XTC_3.0 | [xtc_stats(3)]({{ '/reference/api/xtc_stats/' | relative_url }}) | [34_observe/observe.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/34_observe/observe.c) |
| `xtc_monitor` | `xtc_proc.h` | stable | XTC_3.0 | [xtc_proc(3)]({{ '/reference/api/xtc_proc/' | relative_url }}) | [05_rexis/main.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/05_rexis/main.c) |
| `xtc_ncpus` | `xtc_base.h` | stable | XTC_3.0 | [xtc_free(3)]({{ '/reference/api/xtc_free/' | relative_url }}) | [06_sqlxtc/bufmgr.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/06_sqlxtc/bufmgr.c) |
| `xtc_net_accept` | `xtc_net.h` | stable | XTC_3.0 | [xtc_net(3)]({{ '/reference/api/xtc_net/' | relative_url }}) | [05_rexis/main.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/05_rexis/main.c) |
| `xtc_net_addr_get` | `xtc_net.h` | stable | XTC_3.0 | [xtc_net(3)]({{ '/reference/api/xtc_net/' | relative_url }}) | [snippet 33_udp_batch.c](https://codeberg.org/gregburd/libxtc/src/branch/main/docs/_includes/snippets/33_udp_batch.c) |
| `xtc_net_addr_set` | `xtc_net.h` | stable | XTC_3.0 | [xtc_net(3)]({{ '/reference/api/xtc_net/' | relative_url }}) | [snippet 33_udp_batch.c](https://codeberg.org/gregburd/libxtc/src/branch/main/docs/_includes/snippets/33_udp_batch.c) |
| `xtc_net_apply_tcp_opts` | `xtc_net.h` | stable | XTC_3.0 | [xtc_net(3)]({{ '/reference/api/xtc_net/' | relative_url }}) | [05_rexis/main.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/05_rexis/main.c) |
| `xtc_net_apply_tcp_opts_ex` | `xtc_net.h` | stable | XTC_3.0 | [xtc_net(3)]({{ '/reference/api/xtc_net/' | relative_url }}) | [31_discod/discod.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/31_discod/discod.c) |
| `xtc_net_close` | `xtc_net.h` | stable | XTC_3.0 | [xtc_net(3)]({{ '/reference/api/xtc_net/' | relative_url }}) | [05_rexis/conn.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/05_rexis/conn.c) |
| `xtc_net_dial` | `xtc_net.h` | stable | XTC_3.0 | [xtc_net(3)]({{ '/reference/api/xtc_net/' | relative_url }}) | [snippet 13_tcp_echo.c](https://codeberg.org/gregburd/libxtc/src/branch/main/docs/_includes/snippets/13_tcp_echo.c) |
| `xtc_net_dial_deadline` | `xtc_net.h` | stable | XTC_3.0 | [xtc_net(3)]({{ '/reference/api/xtc_net/' | relative_url }}) | [29_tlsfront/tlsfront.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/29_tlsfront/tlsfront.c) |
| `xtc_net_listen` | `xtc_net.h` | stable | XTC_3.0 | [xtc_net(3)]({{ '/reference/api/xtc_net/' | relative_url }}) | [05_rexis/main.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/05_rexis/main.c) |
| `xtc_net_listen_backlog` | `xtc_net.h` | stable | XTC_3.0 | [xtc_net(3)]({{ '/reference/api/xtc_net/' | relative_url }}) | [29_tlsfront/tlsfront.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/29_tlsfront/tlsfront.c) |
| `xtc_net_recv_frame` | `xtc_net.h` | stable | XTC_3.0 | [xtc_net(3)]({{ '/reference/api/xtc_net/' | relative_url }}) | [31_discod/discod.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/31_discod/discod.c) |
| `xtc_net_send_frame` | `xtc_net.h` | stable | XTC_3.0 | [xtc_net(3)]({{ '/reference/api/xtc_net/' | relative_url }}) | [31_discod/discod.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/31_discod/discod.c) |
| `xtc_net_send_framev` | `xtc_net.h` | stable | XTC_3.0 | [xtc_net(3)]({{ '/reference/api/xtc_net/' | relative_url }}) | [31_discod/discod.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/31_discod/discod.c) |
| `xtc_net_send_zc` | `xtc_net.h` | stable | XTC_3.0 | [xtc_net(3)]({{ '/reference/api/xtc_net/' | relative_url }}) | [07_kaka/broker.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/07_kaka/broker.c) |
| `xtc_net_sendfile` | `xtc_net.h` | stable | XTC_3.0 | [xtc_net(3)]({{ '/reference/api/xtc_net/' | relative_url }}) | [snippet 32_stream_send.c](https://codeberg.org/gregburd/libxtc/src/branch/main/docs/_includes/snippets/32_stream_send.c) |
| `xtc_net_setnonblock` | `xtc_net.h` | stable | XTC_3.0 | [xtc_net(3)]({{ '/reference/api/xtc_net/' | relative_url }}) | [05_rexis/main.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/05_rexis/main.c) |
| `xtc_net_udp_recvfrom` | `xtc_net.h` | stable | XTC_3.0 | [xtc_net(3)]({{ '/reference/api/xtc_net/' | relative_url }}) | [31_discod/discod.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/31_discod/discod.c) |
| `xtc_net_udp_recvn` | `xtc_net.h` | stable | XTC_3.0 | [xtc_net(3)]({{ '/reference/api/xtc_net/' | relative_url }}) | [snippet 33_udp_batch.c](https://codeberg.org/gregburd/libxtc/src/branch/main/docs/_includes/snippets/33_udp_batch.c) |
| `xtc_net_udp_sendn` | `xtc_net.h` | stable | XTC_3.0 | [xtc_net(3)]({{ '/reference/api/xtc_net/' | relative_url }}) | [snippet 33_udp_batch.c](https://codeberg.org/gregburd/libxtc/src/branch/main/docs/_includes/snippets/33_udp_batch.c) |
| `xtc_net_udp_sendto` | `xtc_net.h` | stable | XTC_3.0 | [xtc_net(3)]({{ '/reference/api/xtc_net/' | relative_url }}) | [31_discod/discod.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/31_discod/discod.c) |
| `xtc_net_udp_socket` | `xtc_net.h` | stable | XTC_3.0 | [xtc_net(3)]({{ '/reference/api/xtc_net/' | relative_url }}) | [31_discod/discod.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/31_discod/discod.c) |
| `xtc_net_unix_dial` | `xtc_net.h` | stable | XTC_3.0 | [xtc_net(3)]({{ '/reference/api/xtc_net/' | relative_url }}) | [31_discod/discod.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/31_discod/discod.c) |
| `xtc_net_unix_listen` | `xtc_net.h` | stable | XTC_3.0 | [xtc_net(3)]({{ '/reference/api/xtc_net/' | relative_url }}) | [09_pgmock/main.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/09_pgmock/main.c) |
| `xtc_net_unix_recv_creds` | `xtc_net.h` | stable | XTC_3.0 | [xtc_net(3)]({{ '/reference/api/xtc_net/' | relative_url }}) | [31_discod/discod.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/31_discod/discod.c) |
| `xtc_net_unix_send_creds` | `xtc_net.h` | stable | XTC_3.0 | [xtc_net(3)]({{ '/reference/api/xtc_net/' | relative_url }}) | [31_discod/discod.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/31_discod/discod.c) |
| `xtc_notify_create` | `xtc_sync.h` | stable | XTC_3.0 | [xtc_sync(3)]({{ '/reference/api/xtc_sync/' | relative_url }}) | [06_sqlxtc/wal.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/06_sqlxtc/wal.c) |
| `xtc_notify_create_opts` | `xtc_sync.h` | stable | XTC_3.0 | [xtc_sync(3)]({{ '/reference/api/xtc_sync/' | relative_url }}) | [22_drain/drain.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/22_drain/drain.c) |
| `xtc_notify_destroy` | `xtc_sync.h` | stable | XTC_3.0 | [xtc_sync(3)]({{ '/reference/api/xtc_sync/' | relative_url }}) | [06_sqlxtc/wal.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/06_sqlxtc/wal.c) |
| `xtc_notify_signal` | `xtc_sync.h` | stable | XTC_3.0 | [xtc_sync(3)]({{ '/reference/api/xtc_sync/' | relative_url }}) | [06_sqlxtc/wal.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/06_sqlxtc/wal.c) |
| `xtc_notify_wait` | `xtc_sync.h` | stable | XTC_3.0 | [xtc_sync(3)]({{ '/reference/api/xtc_sync/' | relative_url }}) | [06_sqlxtc/wal.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/06_sqlxtc/wal.c) |
| `xtc_numa_current_node` | `xtc_base.h` | stable | XTC_3.0 | [xtc_free(3)]({{ '/reference/api/xtc_free/' | relative_url }}) | [33_confd/confd.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/33_confd/confd.c) |
| `xtc_numa_nnodes` | `xtc_base.h` | stable | XTC_3.0 | [xtc_free(3)]({{ '/reference/api/xtc_free/' | relative_url }}) | [06_sqlxtc/bufmgr.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/06_sqlxtc/bufmgr.c) |
| `xtc_numa_node_of_cpu` | `xtc_base.h` | stable | XTC_3.0 | [xtc_free(3)]({{ '/reference/api/xtc_free/' | relative_url }}) | [06_sqlxtc/bufmgr.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/06_sqlxtc/bufmgr.c) |
| `xtc_osproc_call` | `xtc_osproc.h` | stable | XTC_3.0 | [xtc_osproc(3)]({{ '/reference/api/xtc_osproc/' | relative_url }}) | [30_sandbox/sandbox.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/30_sandbox/sandbox.c) |
| `xtc_osproc_ctrl_fd` | `xtc_osproc.h` | stable | XTC_3.0 | [xtc_osproc(3)]({{ '/reference/api/xtc_osproc/' | relative_url }}) | [30_sandbox/sandbox.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/30_sandbox/sandbox.c) |
| `xtc_osproc_destroy` | `xtc_osproc.h` | stable | XTC_3.0 | [xtc_osproc(3)]({{ '/reference/api/xtc_osproc/' | relative_url }}) | [30_sandbox/sandbox.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/30_sandbox/sandbox.c) |
| `xtc_osproc_isolated_spawn` | `xtc_osproc.h` | stable | XTC_3.0 | [xtc_osproc(3)]({{ '/reference/api/xtc_osproc/' | relative_url }}) | [30_sandbox/sandbox.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/30_sandbox/sandbox.c) |
| `xtc_osproc_pid` | `xtc_osproc.h` | stable | XTC_3.0 | [xtc_osproc(3)]({{ '/reference/api/xtc_osproc/' | relative_url }}) | [30_sandbox/sandbox.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/30_sandbox/sandbox.c) |
| `xtc_osproc_serve` | `xtc_osproc.h` | stable | XTC_3.0 | [xtc_osproc(3)]({{ '/reference/api/xtc_osproc/' | relative_url }}) | [30_sandbox/sandbox.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/30_sandbox/sandbox.c) |
| `xtc_osproc_signal` | `xtc_osproc.h` | stable | XTC_3.0 | [xtc_osproc(3)]({{ '/reference/api/xtc_osproc/' | relative_url }}) | [30_sandbox/sandbox.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/30_sandbox/sandbox.c) |
| `xtc_osproc_spawn` | `xtc_osproc.h` | stable | XTC_3.0 | [xtc_osproc(3)]({{ '/reference/api/xtc_osproc/' | relative_url }}) | [30_sandbox/sandbox.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/30_sandbox/sandbox.c) |
| `xtc_osproc_try_wait` | `xtc_osproc.h` | stable | XTC_3.0 | [xtc_osproc(3)]({{ '/reference/api/xtc_osproc/' | relative_url }}) | [30_sandbox/sandbox.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/30_sandbox/sandbox.c) |
| `xtc_osproc_wait` | `xtc_osproc.h` | stable | XTC_3.0 | [xtc_osproc(3)]({{ '/reference/api/xtc_osproc/' | relative_url }}) | [30_sandbox/sandbox.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/30_sandbox/sandbox.c) |
| `xtc_panic` | `xtc_dump.h` | stable | XTC_3.0 | [xtc_dump(3)]({{ '/reference/api/xtc_dump/' | relative_url }}) |  |
| `xtc_par_create` | `xtc_par.h` | experimental | XTC_3.0 | [xtc_par(3)]({{ '/reference/api/xtc_par/' | relative_url }}) | [34_observe/observe.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/34_observe/observe.c) |
| `xtc_par_destroy` | `xtc_par.h` | experimental | XTC_3.0 | [xtc_par(3)]({{ '/reference/api/xtc_par/' | relative_url }}) | [34_observe/observe.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/34_observe/observe.c) |
| `xtc_par_run` | `xtc_par.h` | experimental | XTC_3.0 | [xtc_par(3)]({{ '/reference/api/xtc_par/' | relative_url }}) | [34_observe/observe.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/34_observe/observe.c) |
| `xtc_par_stats` | `xtc_par.h` | experimental | XTC_3.0 | [xtc_par(3)]({{ '/reference/api/xtc_par/' | relative_url }}) | [34_observe/observe.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/34_observe/observe.c) |
| `xtc_pdict_clear` | `xtc_pdict.h` | stable | XTC_3.0 | [xtc_pdict(3)]({{ '/reference/api/xtc_pdict/' | relative_url }}) | [17_checkout/checkout.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/17_checkout/checkout.c) |
| `xtc_pdict_count` | `xtc_pdict.h` | stable | XTC_3.0 | [xtc_pdict(3)]({{ '/reference/api/xtc_pdict/' | relative_url }}) | [17_checkout/checkout.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/17_checkout/checkout.c) |
| `xtc_pdict_erase` | `xtc_pdict.h` | stable | XTC_3.0 | [xtc_pdict(3)]({{ '/reference/api/xtc_pdict/' | relative_url }}) | [27_tenants/tenants.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/27_tenants/tenants.c) |
| `xtc_pdict_get` | `xtc_pdict.h` | stable | XTC_3.0 | [xtc_pdict(3)]({{ '/reference/api/xtc_pdict/' | relative_url }}) | [17_checkout/checkout.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/17_checkout/checkout.c) |
| `xtc_pdict_put` | `xtc_pdict.h` | stable | XTC_3.0 | [xtc_pdict(3)]({{ '/reference/api/xtc_pdict/' | relative_url }}) | [17_checkout/checkout.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/17_checkout/checkout.c) |
| `xtc_pdict_put_with_dtor` | `xtc_pdict.h` | stable | XTC_3.0 | [xtc_pdict(3)]({{ '/reference/api/xtc_pdict/' | relative_url }}) | [27_tenants/tenants.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/27_tenants/tenants.c) |
| `xtc_pg_count` | `xtc_pg.h` | stable | XTC_3.0 | [xtc_pg(3)]({{ '/reference/api/xtc_pg/' | relative_url }}) | [05_rexis/cmd.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/05_rexis/cmd.c) |
| `xtc_pg_join` | `xtc_pg.h` | stable | XTC_3.0 | [xtc_pg(3)]({{ '/reference/api/xtc_pg/' | relative_url }}) | deprecated: use xtc_pg_subscribe |
| `xtc_pg_leave` | `xtc_pg.h` | stable | XTC_3.0 | [xtc_pg(3)]({{ '/reference/api/xtc_pg/' | relative_url }}) | deprecated: use xtc_pg_unsubscribe |
| `xtc_pg_members` | `xtc_pg.h` | stable | XTC_3.0 | [xtc_pg(3)]({{ '/reference/api/xtc_pg/' | relative_url }}) | [31_discod/discod.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/31_discod/discod.c) |
| `xtc_pg_send` | `xtc_pg.h` | stable | XTC_3.0 | [xtc_pg(3)]({{ '/reference/api/xtc_pg/' | relative_url }}) | [31_discod/discod.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/31_discod/discod.c) |
| `xtc_pg_send_owned` | `xtc_pg.h` | stable | XTC_3.0 | [xtc_pg(3)]({{ '/reference/api/xtc_pg/' | relative_url }}) | [05_rexis/cmd.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/05_rexis/cmd.c) |
| `xtc_pg_subscribe` | `xtc_pg.h` | stable | XTC_3.0 | [xtc_pg(3)]({{ '/reference/api/xtc_pg/' | relative_url }}) | [05_rexis/cmd.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/05_rexis/cmd.c) |
| `xtc_pg_unsubscribe` | `xtc_pg.h` | stable | XTC_3.0 | [xtc_pg(3)]({{ '/reference/api/xtc_pg/' | relative_url }}) | [05_rexis/cmd.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/05_rexis/cmd.c) |
| `xtc_pg_wake` | `xtc_pg.h` | stable | XTC_3.0 | [xtc_pg(3)]({{ '/reference/api/xtc_pg/' | relative_url }}) | [31_discod/discod.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/31_discod/discod.c) |
| `xtc_pkey_alloc` | `xtc_pkey.h` | experimental | XTC_3.0 | [xtc_pkey(3)]({{ '/reference/api/xtc_pkey/' | relative_url }}) | [27_tenants/tenants.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/27_tenants/tenants.c) |
| `xtc_pkey_free` | `xtc_pkey.h` | experimental | XTC_3.0 | [xtc_pkey(3)]({{ '/reference/api/xtc_pkey/' | relative_url }}) | [27_tenants/tenants.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/27_tenants/tenants.c) |
| `xtc_pkey_protect` | `xtc_pkey.h` | experimental | XTC_3.0 | [xtc_pkey(3)]({{ '/reference/api/xtc_pkey/' | relative_url }}) | [27_tenants/tenants.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/27_tenants/tenants.c) |
| `xtc_pkey_set_access` | `xtc_pkey.h` | experimental | XTC_3.0 | [xtc_pkey(3)]({{ '/reference/api/xtc_pkey/' | relative_url }}) | [27_tenants/tenants.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/27_tenants/tenants.c) |
| `xtc_pkey_supported` | `xtc_pkey.h` | experimental | XTC_3.0 | [xtc_pkey(3)]({{ '/reference/api/xtc_pkey/' | relative_url }}) | [27_tenants/tenants.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/27_tenants/tenants.c) |
| `xtc_pool_add` | `xtc_pool.h` | stable | XTC_3.0 | [xtc_pool(3)]({{ '/reference/api/xtc_pool/' | relative_url }}) | [17_checkout/checkout.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/17_checkout/checkout.c) |
| `xtc_pool_available` | `xtc_pool.h` | stable | XTC_3.0 | [xtc_pool(3)]({{ '/reference/api/xtc_pool/' | relative_url }}) | [17_checkout/checkout.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/17_checkout/checkout.c) |
| `xtc_pool_capacity` | `xtc_pool.h` | stable | XTC_3.0 | [xtc_pool(3)]({{ '/reference/api/xtc_pool/' | relative_url }}) | [17_checkout/checkout.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/17_checkout/checkout.c) |
| `xtc_pool_checkin` | `xtc_pool.h` | stable | XTC_3.0 | [xtc_pool(3)]({{ '/reference/api/xtc_pool/' | relative_url }}) | [17_checkout/checkout.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/17_checkout/checkout.c) |
| `xtc_pool_checkout` | `xtc_pool.h` | stable | XTC_3.0 | [xtc_pool(3)]({{ '/reference/api/xtc_pool/' | relative_url }}) | [17_checkout/checkout.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/17_checkout/checkout.c) |
| `xtc_pool_create` | `xtc_pool.h` | stable | XTC_3.0 | [xtc_pool(3)]({{ '/reference/api/xtc_pool/' | relative_url }}) | [17_checkout/checkout.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/17_checkout/checkout.c) |
| `xtc_pool_destroy` | `xtc_pool.h` | stable | XTC_3.0 | [xtc_pool(3)]({{ '/reference/api/xtc_pool/' | relative_url }}) | [17_checkout/checkout.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/17_checkout/checkout.c) |
| `xtc_preempt_arm` | `xtc_preempt.h` | stable | XTC_3.0 | [xtc_preempt(3)]({{ '/reference/api/xtc_preempt/' | relative_url }}) | [36_compute/offload.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/36_compute/offload.c) |
| `xtc_preempt_disarm` | `xtc_preempt.h` | stable | XTC_3.0 | [xtc_preempt(3)]({{ '/reference/api/xtc_preempt/' | relative_url }}) | [36_compute/offload.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/36_compute/offload.c) |
| `xtc_preempt_involuntary_supported` | `xtc_preempt_involuntary.h` | experimental | XTC_3.0 | [xtc_preempt_involuntary(3)]({{ '/reference/api/xtc_preempt_involuntary/' | relative_url }}) | [36_compute/offload.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/36_compute/offload.c) |
| `xtc_preempt_region_add` | `xtc_preempt_involuntary.h` | experimental | XTC_3.0 | [xtc_preempt_involuntary(3)]({{ '/reference/api/xtc_preempt_involuntary/' | relative_url }}) | [36_compute/offload.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/36_compute/offload.c) |
| `xtc_preempt_set_involuntary` | `xtc_preempt_involuntary.h` | experimental | XTC_3.0 | [xtc_runtime(3)]({{ '/reference/api/xtc_runtime/' | relative_url }}) | deprecated: use xtc_runtime_set_preempt_involuntary |
| `xtc_preempt_supported` | `xtc_preempt.h` | stable | XTC_3.0 | [xtc_preempt(3)]({{ '/reference/api/xtc_preempt/' | relative_url }}) | [36_compute/offload.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/36_compute/offload.c) |
| `xtc_preempt_tick_pending` | `xtc_preempt.h` | stable | XTC_3.0 | [xtc_preempt(3)]({{ '/reference/api/xtc_preempt/' | relative_url }}) | [36_compute/offload.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/36_compute/offload.c) |
| `xtc_preempt_ticks` | `xtc_preempt.h` | stable | XTC_3.0 | [xtc_preempt(3)]({{ '/reference/api/xtc_preempt/' | relative_url }}) | [36_compute/offload.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/36_compute/offload.c) |
| `xtc_proc_at_exit` | `xtc_recovery.h` | stable | XTC_3.0 | [xtc_proc(3)]({{ '/reference/api/xtc_proc/' | relative_url }}) | [06_sqlxtc/bufmgr.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/06_sqlxtc/bufmgr.c) |
| `xtc_proc_critical_enter` | `xtc_recovery.h` | stable | XTC_3.0 | [xtc_proc(3)]({{ '/reference/api/xtc_proc/' | relative_url }}) | [06_sqlxtc/keydir.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/06_sqlxtc/keydir.c) |
| `xtc_proc_critical_leave` | `xtc_recovery.h` | stable | XTC_3.0 | [xtc_proc(3)]({{ '/reference/api/xtc_proc/' | relative_url }}) | [06_sqlxtc/keydir.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/06_sqlxtc/keydir.c) |
| `xtc_proc_info` | `xtc_inspect.h` | stable | XTC_3.0 | [xtc_inspect(3)]({{ '/reference/api/xtc_inspect/' | relative_url }}) | [06_sqlxtc/engine.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/06_sqlxtc/engine.c) |
| `xtc_proc_loop` | `xtc_proc.h` | stable | XTC_3.0 | [xtc_proc(3)]({{ '/reference/api/xtc_proc/' | relative_url }}) | [30_sandbox/sandbox.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/30_sandbox/sandbox.c) |
| `xtc_proc_mailbox_stats` | `xtc_proc.h` | stable | XTC_3.0 | [xtc_proc(3)]({{ '/reference/api/xtc_proc/' | relative_url }}) | [snippet 23_recv_join.c](https://codeberg.org/gregburd/libxtc/src/branch/main/docs/_includes/snippets/23_recv_join.c) |
| `xtc_proc_mctx` | `xtc_recovery.h` | stable | XTC_3.0 | [xtc_proc(3)]({{ '/reference/api/xtc_proc/' | relative_url }}) | [24_sessions/sessions.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/24_sessions/sessions.c) |
| `xtc_proc_recovery_cleanup` | `xtc_recovery.h` | stable | XTC_3.0 | [xtc_proc(3)]({{ '/reference/api/xtc_proc/' | relative_url }}) | [24_sessions/sessions.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/24_sessions/sessions.c) |
| `xtc_proc_recovery_disarm` | `xtc_recovery.h` | stable | XTC_3.0 | [xtc_proc(3)]({{ '/reference/api/xtc_proc/' | relative_url }}) | [24_sessions/sessions.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/24_sessions/sessions.c) |
| `xtc_proc_recovery_track` | `xtc_recovery.h` | stable | XTC_3.0 | [xtc_proc(3)]({{ '/reference/api/xtc_proc/' | relative_url }}) | [snippet 29_recovery_untrack.c](https://codeberg.org/gregburd/libxtc/src/branch/main/docs/_includes/snippets/29_recovery_untrack.c) |
| `xtc_proc_recovery_track_fd` | `xtc_recovery.h` | stable | XTC_3.0 | [xtc_proc(3)]({{ '/reference/api/xtc_proc/' | relative_url }}) | [24_sessions/sessions.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/24_sessions/sessions.c) |
| `xtc_proc_recovery_track_locks` | `xtc_recovery.h` | stable | XTC_3.0 | [xtc_proc(3)]({{ '/reference/api/xtc_proc/' | relative_url }}) | [24_sessions/sessions.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/24_sessions/sessions.c) |
| `xtc_proc_recovery_track_mctx` | `xtc_recovery.h` | stable | XTC_3.0 | [xtc_proc(3)]({{ '/reference/api/xtc_proc/' | relative_url }}) | [24_sessions/sessions.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/24_sessions/sessions.c) |
| `xtc_proc_recovery_untrack` | `xtc_recovery.h` | stable | XTC_3.0 | [xtc_proc(3)]({{ '/reference/api/xtc_proc/' | relative_url }}) | [snippet 29_recovery_untrack.c](https://codeberg.org/gregburd/libxtc/src/branch/main/docs/_includes/snippets/29_recovery_untrack.c) |
| `xtc_proc_recovery_untrack_fd` | `xtc_recovery.h` | stable | XTC_3.0 | [xtc_proc(3)]({{ '/reference/api/xtc_proc/' | relative_url }}) | [24_sessions/sessions.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/24_sessions/sessions.c) |
| `xtc_proc_set_class` | `xtc_proc.h` | stable | XTC_3.0 | [xtc_proc(3)]({{ '/reference/api/xtc_proc/' | relative_url }}) | [03_supervised_app.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/03_supervised_app.c) |
| `xtc_proc_set_label` | `xtc_proc.h` | stable | XTC_3.0 | [xtc_proc(3)]({{ '/reference/api/xtc_proc/' | relative_url }}) | [23_quorum/quorum.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/23_quorum/quorum.c) |
| `xtc_proc_set_userdata` | `xtc_proc.h` | stable | XTC_3.0 | [xtc_proc(3)]({{ '/reference/api/xtc_proc/' | relative_url }}) | [24_sessions/sessions.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/24_sessions/sessions.c) |
| `xtc_proc_sleep` | `xtc_proc.h` | stable | XTC_3.0 | [xtc_proc(3)]({{ '/reference/api/xtc_proc/' | relative_url }}) | [05_rexis/conn.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/05_rexis/conn.c) |
| `xtc_proc_spawn` | `xtc_proc.h` | stable | XTC_3.0 | [xtc_proc(3)]({{ '/reference/api/xtc_proc/' | relative_url }}) | [02_proc_pingpong.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/02_proc_pingpong.c) |
| `xtc_proc_spawn_link` | `xtc_proc.h` | stable | XTC_3.0 | [xtc_proc(3)]({{ '/reference/api/xtc_proc/' | relative_url }}) | [24_sessions/sessions.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/24_sessions/sessions.c) |
| `xtc_proc_spawn_monitor` | `xtc_proc.h` | stable | XTC_3.0 | [xtc_proc(3)]({{ '/reference/api/xtc_proc/' | relative_url }}) | [28_inventory/inventory.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/28_inventory/inventory.c) |
| `xtc_proc_trap_exit` | `xtc_proc.h` | stable | XTC_3.0 | [xtc_proc(3)]({{ '/reference/api/xtc_proc/' | relative_url }}) | [24_sessions/sessions.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/24_sessions/sessions.c) |
| `xtc_proc_userdata` | `xtc_proc.h` | stable | XTC_3.0 | [xtc_proc(3)]({{ '/reference/api/xtc_proc/' | relative_url }}) | [24_sessions/sessions.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/24_sessions/sessions.c) |
| `xtc_proc_wait_fd` | `xtc_proc.h` | stable | XTC_3.0 | [xtc_proc(3)]({{ '/reference/api/xtc_proc/' | relative_url }}) | [05_rexis/conn.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/05_rexis/conn.c) |
| `xtc_proc_wake` | `xtc_proc.h` | stable | XTC_3.0 | [xtc_proc(3)]({{ '/reference/api/xtc_proc/' | relative_url }}) | [05_rexis/conn.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/05_rexis/conn.c) |
| `xtc_promise_destroy` | `xtc_future.h` | stable | XTC_3.0 | [xtc_future(3)]({{ '/reference/api/xtc_future/' | relative_url }}) | [23_quorum/quorum.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/23_quorum/quorum.c) |
| `xtc_promise_drop` | `xtc_future.h` | stable | XTC_3.0 | [xtc_future(3)]({{ '/reference/api/xtc_future/' | relative_url }}) | deprecated: use xtc_promise_destroy |
| `xtc_promise_set` | `xtc_future.h` | stable | XTC_3.0 | [xtc_future(3)]({{ '/reference/api/xtc_future/' | relative_url }}) | [13_gpu_batching/mandel.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/13_gpu_batching/mandel.c) |
| `xtc_rand_seed` | `xtc_base.h` | stable | XTC_3.0 | [xtc_env(3)]({{ '/reference/api/xtc_env/' | relative_url }}) | [snippet 05_sharp_edges.c](https://codeberg.org/gregburd/libxtc/src/branch/main/docs/_includes/snippets/05_sharp_edges.c) |
| `xtc_rand_u64` | `xtc_base.h` | stable | XTC_3.0 | [xtc_env(3)]({{ '/reference/api/xtc_env/' | relative_url }}) | [06_sqlxtc/bufmgr.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/06_sqlxtc/bufmgr.c) |
| `xtc_rcu_current_epoch` | `xtc_rcu.h` | stable | XTC_3.0 | [xtc_rcu(3)]({{ '/reference/api/xtc_rcu/' | relative_url }}) | [28_inventory/inventory.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/28_inventory/inventory.c) |
| `xtc_rcu_current_epoch_d` | `xtc_rcu.h` | stable | XTC_3.0 | [xtc_rcu(3)]({{ '/reference/api/xtc_rcu/' | relative_url }}) | deprecated: use xtc_rcu_domain_current_epoch |
| `xtc_rcu_domain_create` | `xtc_rcu.h` | stable | XTC_3.0 | [xtc_rcu(3)]({{ '/reference/api/xtc_rcu/' | relative_url }}) | [28_inventory/inventory.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/28_inventory/inventory.c) |
| `xtc_rcu_domain_current_epoch` | `xtc_rcu.h` | stable | XTC_3.0 | [xtc_rcu(3)]({{ '/reference/api/xtc_rcu/' | relative_url }}) | [28_inventory/inventory.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/28_inventory/inventory.c) |
| `xtc_rcu_domain_destroy` | `xtc_rcu.h` | stable | XTC_3.0 | [xtc_rcu(3)]({{ '/reference/api/xtc_rcu/' | relative_url }}) | [28_inventory/inventory.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/28_inventory/inventory.c) |
| `xtc_rcu_domain_read_lock` | `xtc_rcu.h` | stable | XTC_3.0 | [xtc_rcu(3)]({{ '/reference/api/xtc_rcu/' | relative_url }}) | [28_inventory/inventory.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/28_inventory/inventory.c) |
| `xtc_rcu_domain_read_unlock` | `xtc_rcu.h` | stable | XTC_3.0 | [xtc_rcu(3)]({{ '/reference/api/xtc_rcu/' | relative_url }}) | [28_inventory/inventory.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/28_inventory/inventory.c) |
| `xtc_rcu_domain_retire` | `xtc_rcu.h` | stable | XTC_3.0 | [xtc_rcu(3)]({{ '/reference/api/xtc_rcu/' | relative_url }}) | [28_inventory/inventory.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/28_inventory/inventory.c) |
| `xtc_rcu_domain_retire_async` | `xtc_rcu.h` | stable | XTC_3.0 | [xtc_rcu(3)]({{ '/reference/api/xtc_rcu/' | relative_url }}) | [28_inventory/inventory.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/28_inventory/inventory.c) |
| `xtc_rcu_domain_synchronize` | `xtc_rcu.h` | stable | XTC_3.0 | [xtc_rcu(3)]({{ '/reference/api/xtc_rcu/' | relative_url }}) | [28_inventory/inventory.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/28_inventory/inventory.c) |
| `xtc_rcu_fini` | `xtc_rcu.h` | stable | XTC_3.0 | [xtc_rcu(3)]({{ '/reference/api/xtc_rcu/' | relative_url }}) | [19_edgeacl/edgeacl.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/19_edgeacl/edgeacl.c) |
| `xtc_rcu_init` | `xtc_rcu.h` | stable | XTC_3.0 | [xtc_rcu(3)]({{ '/reference/api/xtc_rcu/' | relative_url }}) | [11_lorb/lob.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/11_lorb/lob.c) |
| `xtc_rcu_read_lock` | `xtc_rcu.h` | stable | XTC_3.0 | [xtc_rcu(3)]({{ '/reference/api/xtc_rcu/' | relative_url }}) | [06_sqlxtc/keydir.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/06_sqlxtc/keydir.c) |
| `xtc_rcu_read_lock_d` | `xtc_rcu.h` | stable | XTC_3.0 | [xtc_rcu(3)]({{ '/reference/api/xtc_rcu/' | relative_url }}) | deprecated: use xtc_rcu_domain_read_lock |
| `xtc_rcu_read_unlock` | `xtc_rcu.h` | stable | XTC_3.0 | [xtc_rcu(3)]({{ '/reference/api/xtc_rcu/' | relative_url }}) | [06_sqlxtc/keydir.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/06_sqlxtc/keydir.c) |
| `xtc_rcu_read_unlock_d` | `xtc_rcu.h` | stable | XTC_3.0 | [xtc_rcu(3)]({{ '/reference/api/xtc_rcu/' | relative_url }}) | deprecated: use xtc_rcu_domain_read_unlock |
| `xtc_rcu_retire` | `xtc_rcu.h` | stable | XTC_3.0 | [xtc_rcu(3)]({{ '/reference/api/xtc_rcu/' | relative_url }}) | [06_sqlxtc/keydir.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/06_sqlxtc/keydir.c) |
| `xtc_rcu_retire_async` | `xtc_rcu.h` | stable | XTC_3.0 | [xtc_rcu(3)]({{ '/reference/api/xtc_rcu/' | relative_url }}) | [28_inventory/inventory.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/28_inventory/inventory.c) |
| `xtc_rcu_retire_async_d` | `xtc_rcu.h` | stable | XTC_3.0 | [xtc_rcu(3)]({{ '/reference/api/xtc_rcu/' | relative_url }}) | deprecated: use xtc_rcu_domain_retire_async |
| `xtc_rcu_retire_d` | `xtc_rcu.h` | stable | XTC_3.0 | [xtc_rcu(3)]({{ '/reference/api/xtc_rcu/' | relative_url }}) | deprecated: use xtc_rcu_domain_retire |
| `xtc_rcu_synchronize` | `xtc_rcu.h` | stable | XTC_3.0 | [xtc_rcu(3)]({{ '/reference/api/xtc_rcu/' | relative_url }}) | [06_sqlxtc/manifest.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/06_sqlxtc/manifest.c) |
| `xtc_rcu_synchronize_d` | `xtc_rcu.h` | stable | XTC_3.0 | [xtc_rcu(3)]({{ '/reference/api/xtc_rcu/' | relative_url }}) | deprecated: use xtc_rcu_domain_synchronize |
| `xtc_realloc` | `xtc_base.h` | stable | XTC_3.0 | [xtc_free(3)]({{ '/reference/api/xtc_free/' | relative_url }}) | [05_rexis/conn.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/05_rexis/conn.c) |
| `xtc_recv` | `xtc_proc.h` | stable | XTC_3.0 | [xtc_proc(3)]({{ '/reference/api/xtc_proc/' | relative_url }}) | [02_proc_pingpong.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/02_proc_pingpong.c) |
| `xtc_recv_correlate` | `xtc_proc.h` | stable | XTC_3.0 | [xtc_proc(3)]({{ '/reference/api/xtc_proc/' | relative_url }}) | [24_sessions/sessions.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/24_sessions/sessions.c) |
| `xtc_recv_mark` | `xtc_proc.h` | stable | XTC_3.0 | [xtc_proc(3)]({{ '/reference/api/xtc_proc/' | relative_url }}) | [24_sessions/sessions.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/24_sessions/sessions.c) |
| `xtc_recv_match` | `xtc_proc.h` | stable | XTC_3.0 | [xtc_proc(3)]({{ '/reference/api/xtc_proc/' | relative_url }}) | [30_sandbox/sandbox.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/30_sandbox/sandbox.c) |
| `xtc_recv_match_ex` | `xtc_proc.h` | stable | XTC_3.0 | [xtc_proc(3)]({{ '/reference/api/xtc_proc/' | relative_url }}) | [24_sessions/sessions.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/24_sessions/sessions.c) |
| `xtc_recv_match_since` | `xtc_proc.h` | stable | XTC_3.0 | [xtc_proc(3)]({{ '/reference/api/xtc_proc/' | relative_url }}) | [24_sessions/sessions.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/24_sessions/sessions.c) |
| `xtc_reg_count` | `xtc_reg.h` | stable | XTC_3.0 | [xtc_reg(3)]({{ '/reference/api/xtc_reg/' | relative_url }}) | [31_discod/discod.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/31_discod/discod.c) |
| `xtc_reg_create` | `xtc_reg.h` | stable | XTC_3.0 | [xtc_reg(3)]({{ '/reference/api/xtc_reg/' | relative_url }}) | [20_jobq/jobq.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/20_jobq/jobq.c) |
| `xtc_reg_del` | `xtc_reg.h` | stable | XTC_3.0 | [xtc_reg(3)]({{ '/reference/api/xtc_reg/' | relative_url }}) | [20_jobq/jobq.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/20_jobq/jobq.c) |
| `xtc_reg_destroy` | `xtc_reg.h` | stable | XTC_3.0 | [xtc_reg(3)]({{ '/reference/api/xtc_reg/' | relative_url }}) | [20_jobq/jobq.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/20_jobq/jobq.c) |
| `xtc_reg_drop_pid` | `xtc_reg.h` | stable | XTC_3.0 | [xtc_reg(3)]({{ '/reference/api/xtc_reg/' | relative_url }}) | [05_rexis/conn.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/05_rexis/conn.c) |
| `xtc_reg_get` | `xtc_reg.h` | stable | XTC_3.0 | [xtc_reg(3)]({{ '/reference/api/xtc_reg/' | relative_url }}) | [20_jobq/jobq.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/20_jobq/jobq.c) |
| `xtc_reg_members` | `xtc_reg.h` | stable | XTC_3.0 | [xtc_reg(3)]({{ '/reference/api/xtc_reg/' | relative_url }}) | [31_discod/discod.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/31_discod/discod.c) |
| `xtc_reg_put` | `xtc_reg.h` | stable | XTC_3.0 | [xtc_reg(3)]({{ '/reference/api/xtc_reg/' | relative_url }}) | [20_jobq/jobq.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/20_jobq/jobq.c) |
| `xtc_reg_reaper` | `xtc_reg.h` | stable | XTC_3.0 | [xtc_reg(3)]({{ '/reference/api/xtc_reg/' | relative_url }}) | [31_discod/discod.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/31_discod/discod.c) |
| `xtc_reg_register` | `xtc_reg.h` | stable | XTC_3.0 | [xtc_reg(3)]({{ '/reference/api/xtc_reg/' | relative_url }}) | deprecated: use xtc_reg_put |
| `xtc_reg_register_dup` | `xtc_reg.h` | stable | XTC_3.0 | [xtc_reg(3)]({{ '/reference/api/xtc_reg/' | relative_url }}) | deprecated: use xtc_reg_put |
| `xtc_reg_register_mon` | `xtc_reg.h` | stable | XTC_3.0 | [xtc_reg(3)]({{ '/reference/api/xtc_reg/' | relative_url }}) | deprecated: use xtc_reg_put |
| `xtc_reg_send_wait` | `xtc_reg.h` | stable | XTC_3.0 | [xtc_reg(3)]({{ '/reference/api/xtc_reg/' | relative_url }}) | [30_sandbox/ocrd.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/30_sandbox/ocrd.c) |
| `xtc_reg_unregister` | `xtc_reg.h` | stable | XTC_3.0 | [xtc_reg(3)]({{ '/reference/api/xtc_reg/' | relative_url }}) | deprecated: use xtc_reg_del |
| `xtc_reg_unregister_pid` | `xtc_reg.h` | stable | XTC_3.0 | [xtc_reg(3)]({{ '/reference/api/xtc_reg/' | relative_url }}) | deprecated: use xtc_reg_del |
| `xtc_reg_visit` | `xtc_reg.h` | stable | XTC_3.0 | [xtc_reg(3)]({{ '/reference/api/xtc_reg/' | relative_url }}) | [31_discod/discod.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/31_discod/discod.c) |
| `xtc_reg_whereis` | `xtc_reg.h` | stable | XTC_3.0 | [xtc_reg(3)]({{ '/reference/api/xtc_reg/' | relative_url }}) | deprecated: use xtc_reg_get |
| `xtc_reg_whereis_wait` | `xtc_reg.h` | stable | XTC_3.0 | [xtc_reg(3)]({{ '/reference/api/xtc_reg/' | relative_url }}) | [30_sandbox/ocrd.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/30_sandbox/ocrd.c) |
| `xtc_res_acquire` | `xtc_res.h` | stable | XTC_3.0 | [xtc_res(3)]({{ '/reference/api/xtc_res/' | relative_url }}) | [05_rexis/conn.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/05_rexis/conn.c) |
| `xtc_res_attach_mctx` | `xtc_res.h` | stable | XTC_3.0 | [xtc_res(3)]({{ '/reference/api/xtc_res/' | relative_url }}) | [27_tenants/tenants.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/27_tenants/tenants.c) |
| `xtc_res_attach_net` | `xtc_res.h` | stable | XTC_3.0 | [xtc_res(3)]({{ '/reference/api/xtc_res/' | relative_url }}) | [05_rexis/main.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/05_rexis/main.c) |
| `xtc_res_high` | `xtc_res.h` | stable | XTC_3.0 | [xtc_res(3)]({{ '/reference/api/xtc_res/' | relative_url }}) | [27_tenants/tenants.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/27_tenants/tenants.c) |
| `xtc_res_init` | `xtc_res.h` | stable | XTC_3.0 | [xtc_res(3)]({{ '/reference/api/xtc_res/' | relative_url }}) | [05_rexis/main.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/05_rexis/main.c) |
| `xtc_res_rejects` | `xtc_res.h` | stable | XTC_3.0 | [xtc_res(3)]({{ '/reference/api/xtc_res/' | relative_url }}) | [27_tenants/tenants.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/27_tenants/tenants.c) |
| `xtc_res_release` | `xtc_res.h` | stable | XTC_3.0 | [xtc_res(3)]({{ '/reference/api/xtc_res/' | relative_url }}) | [05_rexis/conn.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/05_rexis/conn.c) |
| `xtc_res_set_alert` | `xtc_res.h` | stable | XTC_3.0 | [xtc_res(3)]({{ '/reference/api/xtc_res/' | relative_url }}) | [27_tenants/tenants.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/27_tenants/tenants.c) |
| `xtc_res_set_alert_fn` | `xtc_res.h` | stable | XTC_3.0 | [xtc_res(3)]({{ '/reference/api/xtc_res/' | relative_url }}) | [27_tenants/tenants.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/27_tenants/tenants.c) |
| `xtc_res_set_cap` | `xtc_res.h` | stable | XTC_3.0 | [xtc_res(3)]({{ '/reference/api/xtc_res/' | relative_url }}) | [05_rexis/main.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/05_rexis/main.c) |
| `xtc_res_used` | `xtc_res.h` | stable | XTC_3.0 | [xtc_res(3)]({{ '/reference/api/xtc_res/' | relative_url }}) | [05_rexis/metrics.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/05_rexis/metrics.c) |
| `xtc_room_decode` | `xtc_proc.h` | stable | XTC_3.0 | [xtc_proc(3)]({{ '/reference/api/xtc_proc/' | relative_url }}) | [24_sessions/sessions.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/24_sessions/sessions.c) |
| `xtc_runtime_get_alloc_audit` | `xtc_runtime.h` | stable | XTC_3.0 | [xtc_runtime(3)]({{ '/reference/api/xtc_runtime/' | relative_url }}) | [33_confd/confd.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/33_confd/confd.c) |
| `xtc_runtime_get_blocking_cpus` | `xtc_runtime.h` | stable | XTC_3.0 | [xtc_runtime(3)]({{ '/reference/api/xtc_runtime/' | relative_url }}) | [36_compute/offload.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/36_compute/offload.c) |
| `xtc_runtime_get_blocking_sched` | `xtc_runtime.h` | stable | XTC_3.0 | [xtc_runtime(3)]({{ '/reference/api/xtc_runtime/' | relative_url }}) | [36_compute/offload.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/36_compute/offload.c) |
| `xtc_runtime_get_blocking_threads` | `xtc_runtime.h` | stable | XTC_3.0 | [xtc_runtime(3)]({{ '/reference/api/xtc_runtime/' | relative_url }}) | [33_confd/confd.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/33_confd/confd.c) |
| `xtc_runtime_get_iowq_workers` | `xtc_runtime.h` | stable | XTC_3.0 | [xtc_runtime(3)]({{ '/reference/api/xtc_runtime/' | relative_url }}) | [33_confd/confd.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/33_confd/confd.c) |
| `xtc_runtime_get_metrics` | `xtc_runtime.h` | stable | XTC_3.0 | [xtc_runtime(3)]({{ '/reference/api/xtc_runtime/' | relative_url }}) | [34_observe/observe.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/34_observe/observe.c) |
| `xtc_runtime_get_preempt_involuntary` | `xtc_runtime.h` | stable | XTC_3.0 | [xtc_runtime(3)]({{ '/reference/api/xtc_runtime/' | relative_url }}) | [33_confd/confd.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/33_confd/confd.c) |
| `xtc_runtime_get_stack_reclaim` | `xtc_runtime.h` | stable | XTC_3.0 | [xtc_runtime(3)]({{ '/reference/api/xtc_runtime/' | relative_url }}) | [33_confd/confd.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/33_confd/confd.c) |
| `xtc_runtime_get_stack_size` | `xtc_runtime.h` | stable | XTC_3.0 | [xtc_runtime(3)]({{ '/reference/api/xtc_runtime/' | relative_url }}) | [33_confd/confd.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/33_confd/confd.c) |
| `xtc_runtime_info` | `xtc_runtime.h` | stable | XTC_3.0 | [xtc_inspect(3)]({{ '/reference/api/xtc_inspect/' | relative_url }}) | [33_confd/confd.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/33_confd/confd.c) |
| `xtc_runtime_set_alloc_audit` | `xtc_runtime.h` | stable | XTC_3.0 | [xtc_runtime(3)]({{ '/reference/api/xtc_runtime/' | relative_url }}) | [27_tenants/tenants.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/27_tenants/tenants.c) |
| `xtc_runtime_set_blocking_cpus` | `xtc_runtime.h` | stable | XTC_3.0 | [xtc_runtime(3)]({{ '/reference/api/xtc_runtime/' | relative_url }}) | [36_compute/offload.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/36_compute/offload.c) |
| `xtc_runtime_set_blocking_sched` | `xtc_runtime.h` | stable | XTC_3.0 | [xtc_runtime(3)]({{ '/reference/api/xtc_runtime/' | relative_url }}) | [36_compute/offload.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/36_compute/offload.c) |
| `xtc_runtime_set_blocking_threads` | `xtc_runtime.h` | stable | XTC_3.0 | [xtc_runtime(3)]({{ '/reference/api/xtc_runtime/' | relative_url }}) | [22_drain/drain.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/22_drain/drain.c) |
| `xtc_runtime_set_iowq_workers` | `xtc_runtime.h` | stable | XTC_3.0 | [xtc_runtime(3)]({{ '/reference/api/xtc_runtime/' | relative_url }}) | [07_kaka/main.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/07_kaka/main.c) |
| `xtc_runtime_set_metrics` | `xtc_runtime.h` | stable | XTC_3.0 | [xtc_runtime(3)]({{ '/reference/api/xtc_runtime/' | relative_url }}) | [34_observe/observe.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/34_observe/observe.c) |
| `xtc_runtime_set_preempt_involuntary` | `xtc_runtime.h` | stable | XTC_3.0 | [xtc_runtime(3)]({{ '/reference/api/xtc_runtime/' | relative_url }}) | [33_confd/confd.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/33_confd/confd.c) |
| `xtc_runtime_set_stack_reclaim` | `xtc_runtime.h` | stable | XTC_3.0 | [xtc_runtime(3)]({{ '/reference/api/xtc_runtime/' | relative_url }}) | [24_sessions/sessions.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/24_sessions/sessions.c) |
| `xtc_runtime_set_stack_size` | `xtc_runtime.h` | stable | XTC_3.0 | [xtc_runtime(3)]({{ '/reference/api/xtc_runtime/' | relative_url }}) | [06_sqlxtc/main.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/06_sqlxtc/main.c) |
| `xtc_runtime_tuning_check` | `xtc_stats.h` | stable | XTC_3.0 | [xtc_stats(3)]({{ '/reference/api/xtc_stats/' | relative_url }}) | [33_confd/confd.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/33_confd/confd.c) |
| `xtc_runtime_tuning_check_ex` | `xtc_stats.h` | stable | XTC_3.0 | [xtc_stats(3)]({{ '/reference/api/xtc_stats/' | relative_url }}) | deprecated: use xtc_runtime_tuning_visit |
| `xtc_runtime_tuning_visit` | `xtc_stats.h` | stable | XTC_3.0 | [xtc_stats(3)]({{ '/reference/api/xtc_stats/' | relative_url }}) | [33_confd/confd.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/33_confd/confd.c) |
| `xtc_rwlock_create` | `xtc_sync.h` | stable | XTC_3.0 | [xtc_sync(3)]({{ '/reference/api/xtc_sync/' | relative_url }}) | deprecated: use xtc_thrd_rwlock_create |
| `xtc_rwlock_destroy` | `xtc_sync.h` | stable | XTC_3.0 | [xtc_sync(3)]({{ '/reference/api/xtc_sync/' | relative_url }}) | deprecated: use xtc_thrd_rwlock_destroy |
| `xtc_rwlock_rdlock` | `xtc_sync.h` | stable | XTC_3.0 | [xtc_sync(3)]({{ '/reference/api/xtc_sync/' | relative_url }}) | deprecated: use xtc_thrd_rwlock_rdlock |
| `xtc_rwlock_unlock` | `xtc_sync.h` | stable | XTC_3.0 | [xtc_sync(3)]({{ '/reference/api/xtc_sync/' | relative_url }}) | deprecated: use xtc_thrd_rwlock_unlock |
| `xtc_rwlock_wrlock` | `xtc_sync.h` | stable | XTC_3.0 | [xtc_sync(3)]({{ '/reference/api/xtc_sync/' | relative_url }}) | deprecated: use xtc_thrd_rwlock_wrlock |
| `xtc_saga_compensate_failed` | `xtc_saga.h` | stable | XTC_3.0 | [xtc_saga(3)]({{ '/reference/api/xtc_saga/' | relative_url }}) | [17_checkout/checkout.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/17_checkout/checkout.c) |
| `xtc_saga_create` | `xtc_saga.h` | stable | XTC_3.0 | [xtc_saga(3)]({{ '/reference/api/xtc_saga/' | relative_url }}) | [17_checkout/checkout.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/17_checkout/checkout.c) |
| `xtc_saga_destroy` | `xtc_saga.h` | stable | XTC_3.0 | [xtc_saga(3)]({{ '/reference/api/xtc_saga/' | relative_url }}) | [17_checkout/checkout.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/17_checkout/checkout.c) |
| `xtc_saga_failed_step` | `xtc_saga.h` | stable | XTC_3.0 | [xtc_saga(3)]({{ '/reference/api/xtc_saga/' | relative_url }}) | [17_checkout/checkout.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/17_checkout/checkout.c) |
| `xtc_saga_last_error` | `xtc_saga.h` | stable | XTC_3.0 | [xtc_saga(3)]({{ '/reference/api/xtc_saga/' | relative_url }}) | [17_checkout/checkout.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/17_checkout/checkout.c) |
| `xtc_saga_n_completed` | `xtc_saga.h` | stable | XTC_3.0 | [xtc_saga(3)]({{ '/reference/api/xtc_saga/' | relative_url }}) | [17_checkout/checkout.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/17_checkout/checkout.c) |
| `xtc_saga_n_steps` | `xtc_saga.h` | stable | XTC_3.0 | [xtc_saga(3)]({{ '/reference/api/xtc_saga/' | relative_url }}) | [17_checkout/checkout.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/17_checkout/checkout.c) |
| `xtc_saga_run` | `xtc_saga.h` | stable | XTC_3.0 | [xtc_saga(3)]({{ '/reference/api/xtc_saga/' | relative_url }}) | [17_checkout/checkout.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/17_checkout/checkout.c) |
| `xtc_saga_step` | `xtc_saga.h` | stable | XTC_3.0 | [xtc_saga(3)]({{ '/reference/api/xtc_saga/' | relative_url }}) | [17_checkout/checkout.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/17_checkout/checkout.c) |
| `xtc_sched_continuous_set` | `xtc_sched.h` | experimental | XTC_3.0 | [xtc_sched(3)]({{ '/reference/api/xtc_sched/' | relative_url }}) | [12_continuous_batching/main.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/12_continuous_batching/main.c) |
| `xtc_sched_get_stats` | `xtc_sched.h` | experimental | XTC_3.0 | [xtc_sched(3)]({{ '/reference/api/xtc_sched/' | relative_url }}) | [36_compute/batch.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/36_compute/batch.c) |
| `xtc_sched_policy_set` | `xtc_sched.h` | experimental | XTC_3.0 | [xtc_sched(3)]({{ '/reference/api/xtc_sched/' | relative_url }}) | [36_compute/batch.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/36_compute/batch.c) |
| `xtc_scope_close` | `xtc_proc.h` | stable | XTC_3.0 | [xtc_scope(3)]({{ '/reference/api/xtc_scope/' | relative_url }}) | deprecated: use xtc_scope_leave |
| `xtc_scope_defer` | `xtc_proc.h` | stable | XTC_3.0 | [xtc_scope(3)]({{ '/reference/api/xtc_scope/' | relative_url }}) | [03_supervised_app.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/03_supervised_app.c) |
| `xtc_scope_enter` | `xtc_proc.h` | stable | XTC_3.0 | [xtc_scope(3)]({{ '/reference/api/xtc_scope/' | relative_url }}) | [03_supervised_app.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/03_supervised_app.c) |
| `xtc_scope_leave` | `xtc_proc.h` | stable | XTC_3.0 | [xtc_scope(3)]({{ '/reference/api/xtc_scope/' | relative_url }}) | [03_supervised_app.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/03_supervised_app.c) |
| `xtc_scope_open` | `xtc_proc.h` | stable | XTC_3.0 | [xtc_scope(3)]({{ '/reference/api/xtc_scope/' | relative_url }}) | deprecated: use xtc_scope_enter |
| `xtc_self` | `xtc_proc.h` | stable | XTC_3.0 | [xtc_proc(3)]({{ '/reference/api/xtc_proc/' | relative_url }}) | [02_proc_pingpong.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/02_proc_pingpong.c) |
| `xtc_sem_acquire` | `xtc_sync.h` | stable | XTC_3.0 | [xtc_sync(3)]({{ '/reference/api/xtc_sync/' | relative_url }}) | [22_drain/drain.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/22_drain/drain.c) |
| `xtc_sem_count` | `xtc_sync.h` | stable | XTC_3.0 | [xtc_sync(3)]({{ '/reference/api/xtc_sync/' | relative_url }}) | [22_drain/drain.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/22_drain/drain.c) |
| `xtc_sem_create` | `xtc_sync.h` | stable | XTC_3.0 | [xtc_sync(3)]({{ '/reference/api/xtc_sync/' | relative_url }}) | [22_drain/drain.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/22_drain/drain.c) |
| `xtc_sem_destroy` | `xtc_sync.h` | stable | XTC_3.0 | [xtc_sync(3)]({{ '/reference/api/xtc_sync/' | relative_url }}) | [22_drain/drain.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/22_drain/drain.c) |
| `xtc_sem_post` | `xtc_sync.h` | stable | XTC_3.0 | [xtc_sync(3)]({{ '/reference/api/xtc_sync/' | relative_url }}) | [22_drain/drain.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/22_drain/drain.c) |
| `xtc_sem_try_acquire` | `xtc_sync.h` | stable | XTC_3.0 | [xtc_sync(3)]({{ '/reference/api/xtc_sync/' | relative_url }}) | [22_drain/drain.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/22_drain/drain.c) |
| `xtc_send` | `xtc_proc.h` | stable | XTC_3.0 | [xtc_proc(3)]({{ '/reference/api/xtc_proc/' | relative_url }}) | [02_proc_pingpong.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/02_proc_pingpong.c) |
| `xtc_send_notify` | `xtc_proc.h` | stable | XTC_3.0 | [xtc_proc(3)]({{ '/reference/api/xtc_proc/' | relative_url }}) | [24_sessions/sessions.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/24_sessions/sessions.c) |
| `xtc_send_owned` | `xtc_proc.h` | stable | XTC_3.0 | [xtc_proc(3)]({{ '/reference/api/xtc_proc/' | relative_url }}) | [07_kaka/broker.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/07_kaka/broker.c) |
| `xtc_send_owned_dtor` | `xtc_proc.h` | stable | XTC_3.0 | [xtc_proc(3)]({{ '/reference/api/xtc_proc/' | relative_url }}) | [24_sessions/sessions.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/24_sessions/sessions.c) |
| `xtc_send_wait` | `xtc_proc.h` | stable | XTC_3.0 | [xtc_proc(3)]({{ '/reference/api/xtc_proc/' | relative_url }}) | [24_sessions/sessions.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/24_sessions/sessions.c) |
| `xtc_set_stack_size` | `xtc_async.h` | stable | XTC_3.0 | [xtc_runtime(3)]({{ '/reference/api/xtc_runtime/' | relative_url }}) | deprecated: use xtc_runtime_set_stack_size |
| `xtc_shard_count` | `xtc_exec.h` | stable | XTC_3.0 | [xtc_exec(3)]({{ '/reference/api/xtc_exec/' | relative_url }}) | [23_quorum/quorum.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/23_quorum/quorum.c) |
| `xtc_shard_id` | `xtc_exec.h` | stable | XTC_3.0 | [xtc_exec(3)]({{ '/reference/api/xtc_exec/' | relative_url }}) | [23_quorum/quorum.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/23_quorum/quorum.c) |
| `xtc_sim_activate` | `xtc_sim.h` | experimental | XTC_3.0 | [xtc_sim(3)]({{ '/reference/api/xtc_sim/' | relative_url }}) | [35_kvlog/dst.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/35_kvlog/dst.c) |
| `xtc_sim_active` | `xtc_sim.h` | experimental | XTC_3.0 | [xtc_sim(3)]({{ '/reference/api/xtc_sim/' | relative_url }}) | [06_sqlxtc/bufmgr.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/06_sqlxtc/bufmgr.c) |
| `xtc_sim_buggify` | `xtc_sim.h` | experimental | XTC_3.0 | [xtc_sim(3)]({{ '/reference/api/xtc_sim/' | relative_url }}) |  |
| `xtc_sim_buggify_active_count` | `xtc_sim.h` | experimental | XTC_3.0 | [xtc_sim(3)]({{ '/reference/api/xtc_sim/' | relative_url }}) | [35_kvlog/dst.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/35_kvlog/dst.c) |
| `xtc_sim_buggify_disable` | `xtc_sim.h` | experimental | XTC_3.0 | [xtc_sim(3)]({{ '/reference/api/xtc_sim/' | relative_url }}) | [20_jobq/dst.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/20_jobq/dst.c) |
| `xtc_sim_buggify_enable` | `xtc_sim.h` | experimental | XTC_3.0 | [xtc_sim(3)]({{ '/reference/api/xtc_sim/' | relative_url }}) | [20_jobq/dst.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/20_jobq/dst.c) |
| `xtc_sim_buggify_fault` | `xtc_sim.h` | experimental | XTC_3.0 | [xtc_sim(3)]({{ '/reference/api/xtc_sim/' | relative_url }}) | [06_sqlxtc/btree.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/06_sqlxtc/btree.c) |
| `xtc_sim_buggify_reached_count` | `xtc_sim.h` | experimental | XTC_3.0 | [xtc_sim(3)]({{ '/reference/api/xtc_sim/' | relative_url }}) | [20_jobq/dst.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/20_jobq/dst.c) |
| `xtc_sim_buggify_site` | `xtc_sim.h` | experimental | XTC_3.0 | [xtc_sim(3)]({{ '/reference/api/xtc_sim/' | relative_url }}) | [20_jobq/dst.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/20_jobq/dst.c) |
| `xtc_sim_check` | `xtc_sim.h` | experimental | XTC_3.0 | [xtc_sim(3)]({{ '/reference/api/xtc_sim/' | relative_url }}) | [35_kvlog/dst.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/35_kvlog/dst.c) |
| `xtc_sim_clock_active` | `xtc_sim.h` | experimental | XTC_3.0 | [xtc_sim(3)]({{ '/reference/api/xtc_sim/' | relative_url }}) | [06_sqlxtc/vxfunc.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/06_sqlxtc/vxfunc.c) |
| `xtc_sim_clock_advance` | `xtc_sim.h` | experimental | XTC_3.0 | [xtc_sim(3)]({{ '/reference/api/xtc_sim/' | relative_url }}) | [36_compute/dst.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/36_compute/dst.c) |
| `xtc_sim_clock_disable` | `xtc_sim.h` | experimental | XTC_3.0 | [xtc_sim(3)]({{ '/reference/api/xtc_sim/' | relative_url }}) | [36_compute/dst.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/36_compute/dst.c) |
| `xtc_sim_clock_enable` | `xtc_sim.h` | experimental | XTC_3.0 | [xtc_sim(3)]({{ '/reference/api/xtc_sim/' | relative_url }}) | [36_compute/dst.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/36_compute/dst.c) |
| `xtc_sim_clock_set` | `xtc_sim.h` | experimental | XTC_3.0 | [xtc_sim(3)]({{ '/reference/api/xtc_sim/' | relative_url }}) | [36_compute/dst.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/36_compute/dst.c) |
| `xtc_sim_clock_skew` | `xtc_sim.h` | experimental | XTC_3.0 | [xtc_sim(3)]({{ '/reference/api/xtc_sim/' | relative_url }}) | [20_jobq/dst.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/20_jobq/dst.c) |
| `xtc_sim_deactivate` | `xtc_sim.h` | experimental | XTC_3.0 | [xtc_sim(3)]({{ '/reference/api/xtc_sim/' | relative_url }}) | [35_kvlog/dst.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/35_kvlog/dst.c) |
| `xtc_sim_exec_run` | `xtc_sim.h` | experimental | XTC_3.0 | [xtc_sim(3)]({{ '/reference/api/xtc_sim/' | relative_url }}) | [20_jobq/dst.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/20_jobq/dst.c) |
| `xtc_sim_external_begin` | `xtc_sim.h` | experimental | XTC_3.0 | [xtc_sim(3)]({{ '/reference/api/xtc_sim/' | relative_url }}) | [36_compute/dst.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/36_compute/dst.c) |
| `xtc_sim_external_complete` | `xtc_sim.h` | experimental | XTC_3.0 | [xtc_sim(3)]({{ '/reference/api/xtc_sim/' | relative_url }}) | [36_compute/dst.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/36_compute/dst.c) |
| `xtc_sim_fault` | `xtc_sim.h` | experimental | XTC_3.0 | [xtc_sim(3)]({{ '/reference/api/xtc_sim/' | relative_url }}) | [35_kvlog/dst.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/35_kvlog/dst.c) |
| `xtc_sim_fault_point` | `xtc_sim.h` | experimental | XTC_3.0 | [xtc_sim(3)]({{ '/reference/api/xtc_sim/' | relative_url }}) | [35_kvlog/kvlog.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/35_kvlog/kvlog.c) |
| `xtc_sim_fault_point_fires` | `xtc_sim.h` | experimental | XTC_3.0 | [xtc_sim(3)]({{ '/reference/api/xtc_sim/' | relative_url }}) | [35_kvlog/dst.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/35_kvlog/dst.c) |
| `xtc_sim_fault_points_disable` | `xtc_sim.h` | experimental | XTC_3.0 | [xtc_sim(3)]({{ '/reference/api/xtc_sim/' | relative_url }}) | [35_kvlog/dst.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/35_kvlog/dst.c) |
| `xtc_sim_fault_points_enable` | `xtc_sim.h` | experimental | XTC_3.0 | [xtc_sim(3)]({{ '/reference/api/xtc_sim/' | relative_url }}) | [35_kvlog/dst.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/35_kvlog/dst.c) |
| `xtc_sim_fault_points_seen` | `xtc_sim.h` | experimental | XTC_3.0 | [xtc_sim(3)]({{ '/reference/api/xtc_sim/' | relative_url }}) | [35_kvlog/dst.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/35_kvlog/dst.c) |
| `xtc_sim_fd_ready_at` | `xtc_sim.h` | experimental | XTC_3.0 | [xtc_sim(3)]({{ '/reference/api/xtc_sim/' | relative_url }}) | [36_compute/dst.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/36_compute/dst.c) |
| `xtc_sim_io_corrupt_disable` | `xtc_sim.h` | experimental | XTC_3.0 | [xtc_sim(3)]({{ '/reference/api/xtc_sim/' | relative_url }}) | [35_kvlog/dst.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/35_kvlog/dst.c) |
| `xtc_sim_io_corrupt_enable` | `xtc_sim.h` | experimental | XTC_3.0 | [xtc_sim(3)]({{ '/reference/api/xtc_sim/' | relative_url }}) | [35_kvlog/dst.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/35_kvlog/dst.c) |
| `xtc_sim_io_durable_end` | `xtc_sim.h` | experimental | XTC_3.0 | [xtc_sim(3)]({{ '/reference/api/xtc_sim/' | relative_url }}) | [35_kvlog/dst.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/35_kvlog/dst.c) |
| `xtc_sim_io_enospc_enable` | `xtc_sim.h` | experimental | XTC_3.0 | [xtc_sim(3)]({{ '/reference/api/xtc_sim/' | relative_url }}) | [35_kvlog/dst.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/35_kvlog/dst.c) |
| `xtc_sim_io_faults_disable` | `xtc_sim.h` | experimental | XTC_3.0 | [xtc_sim(3)]({{ '/reference/api/xtc_sim/' | relative_url }}) | [35_kvlog/dst.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/35_kvlog/dst.c) |
| `xtc_sim_io_faults_enable` | `xtc_sim.h` | experimental | XTC_3.0 | [xtc_sim(3)]({{ '/reference/api/xtc_sim/' | relative_url }}) | [35_kvlog/dst.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/35_kvlog/dst.c) |
| `xtc_sim_io_ns_crash` | `xtc_sim.h` | experimental | XTC_3.0 | [xtc_sim(3)]({{ '/reference/api/xtc_sim/' | relative_url }}) | [35_kvlog/dst.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/35_kvlog/dst.c) |
| `xtc_sim_io_ns_eio_applied_enable` | `xtc_sim.h` | experimental | XTC_3.0 | [xtc_sim(3)]({{ '/reference/api/xtc_sim/' | relative_url }}) | [35_kvlog/dst.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/35_kvlog/dst.c) |
| `xtc_sim_io_ns_enable` | `xtc_sim.h` | experimental | XTC_3.0 | [xtc_sim(3)]({{ '/reference/api/xtc_sim/' | relative_url }}) | [35_kvlog/dst.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/35_kvlog/dst.c) |
| `xtc_sim_io_sector_crash_enable` | `xtc_sim.h` | experimental | XTC_3.0 | [xtc_sim(3)]({{ '/reference/api/xtc_sim/' | relative_url }}) | [35_kvlog/dst.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/35_kvlog/dst.c) |
| `xtc_sim_io_sector_reverted` | `xtc_sim.h` | experimental | XTC_3.0 | [xtc_sim(3)]({{ '/reference/api/xtc_sim/' | relative_url }}) | [35_kvlog/dst.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/35_kvlog/dst.c) |
| `xtc_sim_io_stale_enable` | `xtc_sim.h` | experimental | XTC_3.0 | [xtc_sim(3)]({{ '/reference/api/xtc_sim/' | relative_url }}) | [35_kvlog/dst.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/35_kvlog/dst.c) |
| `xtc_sim_io_wb_enable` | `xtc_sim.h` | experimental | XTC_3.0 | [xtc_sim(3)]({{ '/reference/api/xtc_sim/' | relative_url }}) | [35_kvlog/dst.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/35_kvlog/dst.c) |
| `xtc_sim_net_latency` | `xtc_sim.h` | experimental | XTC_3.0 | [xtc_sim(3)]({{ '/reference/api/xtc_sim/' | relative_url }}) | [20_jobq/dst.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/20_jobq/dst.c) |
| `xtc_sim_nondeterminism_count` | `xtc_sim.h` | experimental | XTC_3.0 | [xtc_sim(3)]({{ '/reference/api/xtc_sim/' | relative_url }}) | [35_kvlog/dst.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/35_kvlog/dst.c) |
| `xtc_sim_partition_clear` | `xtc_sim.h` | experimental | XTC_3.0 | [xtc_sim(3)]({{ '/reference/api/xtc_sim/' | relative_url }}) | [20_jobq/dst.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/20_jobq/dst.c) |
| `xtc_sim_partition_isolate` | `xtc_sim.h` | experimental | XTC_3.0 | [xtc_sim(3)]({{ '/reference/api/xtc_sim/' | relative_url }}) | [20_jobq/dst.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/20_jobq/dst.c) |
| `xtc_sim_partition_set` | `xtc_sim.h` | experimental | XTC_3.0 | [xtc_sim(3)]({{ '/reference/api/xtc_sim/' | relative_url }}) | [36_compute/dst.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/36_compute/dst.c) |
| `xtc_sim_rand` | `xtc_sim.h` | experimental | XTC_3.0 | [xtc_sim(3)]({{ '/reference/api/xtc_sim/' | relative_url }}) | [06_sqlxtc/rowlog.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/06_sqlxtc/rowlog.c) |
| `xtc_sim_sched_pessimal` | `xtc_sim.h` | experimental | XTC_3.0 | [xtc_sim(3)]({{ '/reference/api/xtc_sim/' | relative_url }}) | [20_jobq/dst.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/20_jobq/dst.c) |
| `xtc_sim_set_consistency_check` | `xtc_sim.h` | experimental | XTC_3.0 | [xtc_sim(3)]({{ '/reference/api/xtc_sim/' | relative_url }}) | [20_jobq/dst.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/20_jobq/dst.c) |
| `xtc_sim_state_hash` | `xtc_sim.h` | experimental | XTC_3.0 | [xtc_sim(3)]({{ '/reference/api/xtc_sim/' | relative_url }}) | [20_jobq/dst.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/20_jobq/dst.c) |
| `xtc_sim_strict` | `xtc_sim.h` | experimental | XTC_3.0 | [xtc_sim(3)]({{ '/reference/api/xtc_sim/' | relative_url }}) | [35_kvlog/dst.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/35_kvlog/dst.c) |
| `xtc_sim_swizzle_disable` | `xtc_sim.h` | experimental | XTC_3.0 | [xtc_sim(3)]({{ '/reference/api/xtc_sim/' | relative_url }}) | [20_jobq/dst.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/20_jobq/dst.c) |
| `xtc_sim_swizzle_enable` | `xtc_sim.h` | experimental | XTC_3.0 | [xtc_sim(3)]({{ '/reference/api/xtc_sim/' | relative_url }}) | [20_jobq/dst.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/20_jobq/dst.c) |
| `xtc_slab_alloc` | `xtc_slab.h` | stable | XTC_3.0 | [xtc_slab(3)]({{ '/reference/api/xtc_slab/' | relative_url }}) | [11_lorb/lob.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/11_lorb/lob.c) |
| `xtc_slab_create` | `xtc_slab.h` | stable | XTC_3.0 | [xtc_slab(3)]({{ '/reference/api/xtc_slab/' | relative_url }}) | [11_lorb/lob.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/11_lorb/lob.c) |
| `xtc_slab_destroy` | `xtc_slab.h` | stable | XTC_3.0 | [xtc_slab(3)]({{ '/reference/api/xtc_slab/' | relative_url }}) | [11_lorb/lob.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/11_lorb/lob.c) |
| `xtc_slab_free` | `xtc_slab.h` | stable | XTC_3.0 | [xtc_slab(3)]({{ '/reference/api/xtc_slab/' | relative_url }}) | [11_lorb/lob.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/11_lorb/lob.c) |
| `xtc_slab_offset` | `xtc_slab.h` | stable | XTC_3.0 | [xtc_slab(3)]({{ '/reference/api/xtc_slab/' | relative_url }}) | [27_tenants/tenants.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/27_tenants/tenants.c) |
| `xtc_slab_pressure_create` | `xtc_slab.h` | stable | XTC_3.0 | [xtc_slab(3)]({{ '/reference/api/xtc_slab/' | relative_url }}) | [27_tenants/tenants.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/27_tenants/tenants.c) |
| `xtc_slab_pressure_destroy` | `xtc_slab.h` | stable | XTC_3.0 | [xtc_slab(3)]({{ '/reference/api/xtc_slab/' | relative_url }}) | [27_tenants/tenants.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/27_tenants/tenants.c) |
| `xtc_slab_pressure_listen` | `xtc_slab.h` | stable | XTC_3.0 | [xtc_slab(3)]({{ '/reference/api/xtc_slab/' | relative_url }}) | deprecated: use xtc_slab_pressure_create |
| `xtc_slab_pressure_listen_ex` | `xtc_slab.h` | stable | XTC_3.0 | [xtc_slab(3)]({{ '/reference/api/xtc_slab/' | relative_url }}) | deprecated: use xtc_slab_pressure_create |
| `xtc_slab_pressure_stop` | `xtc_slab.h` | stable | XTC_3.0 | [xtc_slab(3)]({{ '/reference/api/xtc_slab/' | relative_url }}) | deprecated: use xtc_slab_pressure_destroy |
| `xtc_slab_reap` | `xtc_slab.h` | stable | XTC_3.0 | [xtc_slab(3)]({{ '/reference/api/xtc_slab/' | relative_url }}) | [27_tenants/tenants.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/27_tenants/tenants.c) |
| `xtc_slab_reap_all` | `xtc_slab.h` | stable | XTC_3.0 | [xtc_slab(3)]({{ '/reference/api/xtc_slab/' | relative_url }}) | [27_tenants/tenants.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/27_tenants/tenants.c) |
| `xtc_slab_reaper_spawn` | `xtc_slab.h` | stable | XTC_3.0 | [xtc_slab(3)]({{ '/reference/api/xtc_slab/' | relative_url }}) | [27_tenants/tenants.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/27_tenants/tenants.c) |
| `xtc_slab_resolve` | `xtc_slab.h` | stable | XTC_3.0 | [xtc_slab(3)]({{ '/reference/api/xtc_slab/' | relative_url }}) | [27_tenants/tenants.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/27_tenants/tenants.c) |
| `xtc_slab_stat` | `xtc_slab.h` | stable | XTC_3.0 | [xtc_slab(3)]({{ '/reference/api/xtc_slab/' | relative_url }}) | [27_tenants/tenants.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/27_tenants/tenants.c) |
| `xtc_sleep_ns` | `xtc_base.h` | stable | XTC_3.0 | [xtc_free(3)]({{ '/reference/api/xtc_free/' | relative_url }}) | deprecated: use xtc_thrd_sleep_ns |
| `xtc_stack_reclaim_count` | `xtc_async.h` | stable | XTC_3.0 | [xtc_stack_reclaim(3)]({{ '/reference/api/xtc_stack_reclaim/' | relative_url }}) | [24_sessions/sessions.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/24_sessions/sessions.c) |
| `xtc_stack_reclaim_disable` | `xtc_async.h` | stable | XTC_3.0 | [xtc_runtime(3)]({{ '/reference/api/xtc_runtime/' | relative_url }}) | deprecated: use xtc_runtime_set_stack_reclaim |
| `xtc_stack_reclaim_enable` | `xtc_async.h` | stable | XTC_3.0 | [xtc_runtime(3)]({{ '/reference/api/xtc_runtime/' | relative_url }}) | deprecated: use xtc_runtime_set_stack_reclaim |
| `xtc_stack_reclaim_enabled` | `xtc_async.h` | stable | XTC_3.0 | [xtc_runtime(3)]({{ '/reference/api/xtc_runtime/' | relative_url }}) | deprecated: use xtc_runtime_get_stack_reclaim |
| `xtc_stack_size` | `xtc_async.h` | stable | XTC_3.0 | [xtc_runtime(3)]({{ '/reference/api/xtc_runtime/' | relative_url }}) | deprecated: use xtc_runtime_get_stack_size |
| `xtc_stream_create` | `xtc_stream.h` | stable | XTC_3.0 | [xtc_stream(3)]({{ '/reference/api/xtc_stream/' | relative_url }}) | [18_clickstream/clickstream.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/18_clickstream/clickstream.c) |
| `xtc_stream_destroy` | `xtc_stream.h` | stable | XTC_3.0 | [xtc_stream(3)]({{ '/reference/api/xtc_stream/' | relative_url }}) | [18_clickstream/clickstream.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/18_clickstream/clickstream.c) |
| `xtc_stream_filter` | `xtc_stream.h` | stable | XTC_3.0 | [xtc_stream(3)]({{ '/reference/api/xtc_stream/' | relative_url }}) | [18_clickstream/clickstream.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/18_clickstream/clickstream.c) |
| `xtc_stream_for_each` | `xtc_stream.h` | stable | XTC_3.0 | [xtc_stream(3)]({{ '/reference/api/xtc_stream/' | relative_url }}) | [18_clickstream/clickstream.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/18_clickstream/clickstream.c) |
| `xtc_stream_from_demand` | `xtc_stream.h` | stable | XTC_3.0 | [xtc_stream(3)]({{ '/reference/api/xtc_stream/' | relative_url }}) | [32_relay/relay.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/32_relay/relay.c) |
| `xtc_stream_map` | `xtc_stream.h` | stable | XTC_3.0 | [xtc_stream(3)]({{ '/reference/api/xtc_stream/' | relative_url }}) | [18_clickstream/clickstream.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/18_clickstream/clickstream.c) |
| `xtc_stream_next` | `xtc_stream.h` | stable | XTC_3.0 | [xtc_stream(3)]({{ '/reference/api/xtc_stream/' | relative_url }}) | [32_relay/relay.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/32_relay/relay.c) |
| `xtc_strerror` | `xtc_base.h` | stable | XTC_3.0 | [xtc_strerror(3)]({{ '/reference/api/xtc_strerror/' | relative_url }}) | [01_hello_async.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/01_hello_async.c) |
| `xtc_strlcat` | `xtc_base.h` | stable | XTC_3.0 | [xtc_env(3)]({{ '/reference/api/xtc_env/' | relative_url }}) | [22_drain/drain.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/22_drain/drain.c) |
| `xtc_strlcpy` | `xtc_base.h` | stable | XTC_3.0 | [xtc_env(3)]({{ '/reference/api/xtc_env/' | relative_url }}) | [30_sandbox/ocrd.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/30_sandbox/ocrd.c) |
| `xtc_sup_add_child` | `xtc_orc.h` | stable | XTC_3.0 | [xtc_supervisor(3)]({{ '/reference/api/xtc_supervisor/' | relative_url }}) | [31_discod/discod.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/31_discod/discod.c) |
| `xtc_sup_alive` | `xtc_orc.h` | stable | XTC_3.0 | [xtc_supervisor(3)]({{ '/reference/api/xtc_supervisor/' | relative_url }}) | [30_sandbox/ocrd.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/30_sandbox/ocrd.c) |
| `xtc_sup_child_main` | `xtc_orc.h` | stable | XTC_3.0 | [xtc_supervisor(3)]({{ '/reference/api/xtc_supervisor/' | relative_url }}) | [snippet 04_sup_tree.c](https://codeberg.org/gregburd/libxtc/src/branch/main/docs/_includes/snippets/04_sup_tree.c) |
| `xtc_sup_child_restarts` | `xtc_orc.h` | stable | XTC_3.0 | [xtc_supervisor(3)]({{ '/reference/api/xtc_supervisor/' | relative_url }}) | [30_sandbox/ocrd.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/30_sandbox/ocrd.c) |
| `xtc_sup_join` | `xtc_orc.h` | stable | XTC_3.0 | [xtc_supervisor(3)]({{ '/reference/api/xtc_supervisor/' | relative_url }}) | [12_continuous_batching/main.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/12_continuous_batching/main.c) |
| `xtc_sup_n_alive` | `xtc_orc.h` | stable | XTC_3.0 | [xtc_supervisor(3)]({{ '/reference/api/xtc_supervisor/' | relative_url }}) | [30_sandbox/ocrd.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/30_sandbox/ocrd.c) |
| `xtc_sup_n_children` | `xtc_orc.h` | stable | XTC_3.0 | [xtc_supervisor(3)]({{ '/reference/api/xtc_supervisor/' | relative_url }}) | [30_sandbox/ocrd.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/30_sandbox/ocrd.c) |
| `xtc_sup_n_restarts` | `xtc_orc.h` | stable | XTC_3.0 | [xtc_supervisor(3)]({{ '/reference/api/xtc_supervisor/' | relative_url }}) | [30_sandbox/ocrd.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/30_sandbox/ocrd.c) |
| `xtc_sup_start` | `xtc_orc.h` | stable | XTC_3.0 | [xtc_supervisor(3)]({{ '/reference/api/xtc_supervisor/' | relative_url }}) | [12_continuous_batching/main.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/12_continuous_batching/main.c) |
| `xtc_sup_stop` | `xtc_orc.h` | stable | XTC_3.0 | [xtc_supervisor(3)]({{ '/reference/api/xtc_supervisor/' | relative_url }}) | [12_continuous_batching/main.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/12_continuous_batching/main.c) |
| `xtc_svr_call` | `xtc_svr.h` | stable | XTC_3.0 | [xtc_svr(3)]({{ '/reference/api/xtc_svr/' | relative_url }}) | [06_sqlxtc/mvcc.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/06_sqlxtc/mvcc.c) |
| `xtc_svr_call_abortable` | `xtc_svr.h` | stable | XTC_3.0 | [xtc_svr(3)]({{ '/reference/api/xtc_svr/' | relative_url }}) | [32_relay/relay.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/32_relay/relay.c) |
| `xtc_svr_call_name` | `xtc_reg.h` | stable | XTC_3.0 | [xtc_reg(3)]({{ '/reference/api/xtc_reg/' | relative_url }}) | [snippet 04_sup_tree.c](https://codeberg.org/gregburd/libxtc/src/branch/main/docs/_includes/snippets/04_sup_tree.c) |
| `xtc_svr_call_save` | `xtc_svr.h` | stable | XTC_3.0 | [xtc_svr(3)]({{ '/reference/api/xtc_svr/' | relative_url }}) | [06_sqlxtc/mvcc.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/06_sqlxtc/mvcc.c) |
| `xtc_svr_cast` | `xtc_svr.h` | stable | XTC_3.0 | [xtc_svr(3)]({{ '/reference/api/xtc_svr/' | relative_url }}) | [06_sqlxtc/mvcc.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/06_sqlxtc/mvcc.c) |
| `xtc_svr_cast_dtor` | `xtc_svr.h` | stable | XTC_3.0 | [xtc_svr(3)]({{ '/reference/api/xtc_svr/' | relative_url }}) | [32_relay/relay.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/32_relay/relay.c) |
| `xtc_svr_child_main` | `xtc_svr.h` | stable | XTC_3.0 | [xtc_svr(3)]({{ '/reference/api/xtc_svr/' | relative_url }}) | [snippet 04_sup_tree.c](https://codeberg.org/gregburd/libxtc/src/branch/main/docs/_includes/snippets/04_sup_tree.c) |
| `xtc_svr_continue` | `xtc_svr.h` | stable | XTC_3.0 | [xtc_svr(3)]({{ '/reference/api/xtc_svr/' | relative_url }}) | [32_relay/relay.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/32_relay/relay.c) |
| `xtc_svr_join` | `xtc_svr.h` | stable | XTC_3.0 | [xtc_svr(3)]({{ '/reference/api/xtc_svr/' | relative_url }}) | [06_sqlxtc/mvcc.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/06_sqlxtc/mvcc.c) |
| `xtc_svr_pid` | `xtc_svr.h` | stable | XTC_3.0 | [xtc_svr(3)]({{ '/reference/api/xtc_svr/' | relative_url }}) | [06_sqlxtc/mvcc.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/06_sqlxtc/mvcc.c) |
| `xtc_svr_reply` | `xtc_svr.h` | stable | XTC_3.0 | [xtc_svr(3)]({{ '/reference/api/xtc_svr/' | relative_url }}) | [06_sqlxtc/mvcc.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/06_sqlxtc/mvcc.c) |
| `xtc_svr_start` | `xtc_svr.h` | stable | XTC_3.0 | [xtc_svr(3)]({{ '/reference/api/xtc_svr/' | relative_url }}) | [06_sqlxtc/mvcc.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/06_sqlxtc/mvcc.c) |
| `xtc_svr_stop` | `xtc_svr.h` | stable | XTC_3.0 | [xtc_svr(3)]({{ '/reference/api/xtc_svr/' | relative_url }}) | [06_sqlxtc/mvcc.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/06_sqlxtc/mvcc.c) |
| `xtc_tail_app` | `xtc_tail.h` | stable | XTC_3.0 | [xtc_tail(3)]({{ '/reference/api/xtc_tail/' | relative_url }}) | [34_observe/observe.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/34_observe/observe.c) |
| `xtc_tail_app_name` | `xtc_tail.h` | stable | XTC_3.0 | [xtc_tail(3)]({{ '/reference/api/xtc_tail/' | relative_url }}) | [34_observe/observe.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/34_observe/observe.c) |
| `xtc_tail_count` | `xtc_tail.h` | stable | XTC_3.0 | [xtc_tail(3)]({{ '/reference/api/xtc_tail/' | relative_url }}) | [34_observe/observe.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/34_observe/observe.c) |
| `xtc_tail_disable` | `xtc_tail.h` | stable | XTC_3.0 | [xtc_tail(3)]({{ '/reference/api/xtc_tail/' | relative_url }}) | [34_observe/observe.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/34_observe/observe.c) |
| `xtc_tail_dropped` | `xtc_tail.h` | stable | XTC_3.0 | [xtc_tail(3)]({{ '/reference/api/xtc_tail/' | relative_url }}) | [34_observe/observe.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/34_observe/observe.c) |
| `xtc_tail_dump` | `xtc_tail.h` | stable | XTC_3.0 | [xtc_tail(3)]({{ '/reference/api/xtc_tail/' | relative_url }}) | [34_observe/observe.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/34_observe/observe.c) |
| `xtc_tail_dump_dial9` | `xtc_tail.h` | stable | XTC_3.0 | [xtc_tail(3)]({{ '/reference/api/xtc_tail/' | relative_url }}) | [snippet 11_observability.c](https://codeberg.org/gregburd/libxtc/src/branch/main/docs/_includes/snippets/11_observability.c) |
| `xtc_tail_enable` | `xtc_tail.h` | stable | XTC_3.0 | [xtc_tail(3)]({{ '/reference/api/xtc_tail/' | relative_url }}) | [34_observe/observe.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/34_observe/observe.c) |
| `xtc_tail_from_env` | `xtc_tail.h` | stable | XTC_3.0 | [xtc_tail(3)]({{ '/reference/api/xtc_tail/' | relative_url }}) | [34_observe/observe.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/34_observe/observe.c) |
| `xtc_tail_read` | `xtc_tail.h` | stable | XTC_3.0 | [xtc_tail(3)]({{ '/reference/api/xtc_tail/' | relative_url }}) | [34_observe/observe.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/34_observe/observe.c) |
| `xtc_tail_reset` | `xtc_tail.h` | stable | XTC_3.0 | [xtc_tail(3)]({{ '/reference/api/xtc_tail/' | relative_url }}) | [34_observe/observe.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/34_observe/observe.c) |
| `xtc_tail_spill_dial9` | `xtc_tail.h` | stable | XTC_3.0 | [xtc_tail(3)]({{ '/reference/api/xtc_tail/' | relative_url }}) | [snippet 11_observability.c](https://codeberg.org/gregburd/libxtc/src/branch/main/docs/_includes/snippets/11_observability.c) |
| `xtc_task_park_on_fd` | `xtc_loop.h` | stable | XTC_3.0 | [xtc_loop(3)]({{ '/reference/api/xtc_loop/' | relative_url }}) | [24_sessions/sessions.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/24_sessions/sessions.c) |
| `xtc_task_park_on_timer` | `xtc_loop.h` | stable | XTC_3.0 | [xtc_loop(3)]({{ '/reference/api/xtc_loop/' | relative_url }}) | [21_logship/logship.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/21_logship/logship.c) |
| `xtc_task_spawn` | `xtc_loop.h` | stable | XTC_3.0 | [xtc_loop(3)]({{ '/reference/api/xtc_loop/' | relative_url }}) | [21_logship/logship.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/21_logship/logship.c) |
| `xtc_task_waker` | `xtc_loop.h` | stable | XTC_3.0 | [xtc_loop(3)]({{ '/reference/api/xtc_loop/' | relative_url }}) | [21_logship/logship.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/21_logship/logship.c) |
| `xtc_thrd_rwlock_create` | `xtc_sync.h` | stable | XTC_3.0 | [xtc_sync(3)]({{ '/reference/api/xtc_sync/' | relative_url }}) | [22_drain/drain.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/22_drain/drain.c) |
| `xtc_thrd_rwlock_destroy` | `xtc_sync.h` | stable | XTC_3.0 | [xtc_sync(3)]({{ '/reference/api/xtc_sync/' | relative_url }}) | [22_drain/drain.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/22_drain/drain.c) |
| `xtc_thrd_rwlock_rdlock` | `xtc_sync.h` | stable | XTC_3.0 | [xtc_sync(3)]({{ '/reference/api/xtc_sync/' | relative_url }}) | [22_drain/drain.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/22_drain/drain.c) |
| `xtc_thrd_rwlock_unlock` | `xtc_sync.h` | stable | XTC_3.0 | [xtc_sync(3)]({{ '/reference/api/xtc_sync/' | relative_url }}) | [22_drain/drain.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/22_drain/drain.c) |
| `xtc_thrd_rwlock_wrlock` | `xtc_sync.h` | stable | XTC_3.0 | [xtc_sync(3)]({{ '/reference/api/xtc_sync/' | relative_url }}) | [22_drain/drain.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/22_drain/drain.c) |
| `xtc_thrd_sleep_ns` | `xtc_base.h` | stable | XTC_3.0 | [xtc_free(3)]({{ '/reference/api/xtc_free/' | relative_url }}) | [04_lockmgr_demo.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/04_lockmgr_demo.c) |
| `xtc_thrd_wait` | `xtc_thread.h` | experimental | XTC_3.0 | [xtc_thread(3)]({{ '/reference/api/xtc_thread/' | relative_url }}) | [36_compute/offload.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/36_compute/offload.c) |
| `xtc_thread_join` | `xtc_thread.h` | experimental | XTC_3.0 | [xtc_thread(3)]({{ '/reference/api/xtc_thread/' | relative_url }}) | [36_compute/offload.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/36_compute/offload.c) |
| `xtc_thread_register` | `xtc_proc.h` | stable | XTC_3.0 | [xtc_proc(3)]({{ '/reference/api/xtc_proc/' | relative_url }}) | [24_sessions/sessions.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/24_sessions/sessions.c) |
| `xtc_thread_set_cpus` | `xtc_thread.h` | experimental | XTC_3.0 | [xtc_thread(3)]({{ '/reference/api/xtc_thread/' | relative_url }}) | [36_compute/offload.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/36_compute/offload.c) |
| `xtc_thread_set_qos` | `xtc_thread.h` | experimental | XTC_3.0 | [xtc_thread(3)]({{ '/reference/api/xtc_thread/' | relative_url }}) | [36_compute/offload.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/36_compute/offload.c) |
| `xtc_thread_set_sched` | `xtc_thread.h` | experimental | XTC_3.0 | [xtc_thread(3)]({{ '/reference/api/xtc_thread/' | relative_url }}) | [36_compute/offload.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/36_compute/offload.c) |
| `xtc_thread_spawn` | `xtc_thread.h` | experimental | XTC_3.0 | [xtc_thread(3)]({{ '/reference/api/xtc_thread/' | relative_url }}) | [36_compute/offload.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/36_compute/offload.c) |
| `xtc_timer_cancel` | `xtc_loop.h` | stable | XTC_3.0 | [xtc_loop(3)]({{ '/reference/api/xtc_loop/' | relative_url }}) | [21_logship/logship.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/21_logship/logship.c) |
| `xtc_timer_detach` | `xtc_loop.h` | stable | XTC_3.0 | [xtc_loop(3)]({{ '/reference/api/xtc_loop/' | relative_url }}) | [21_logship/logship.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/21_logship/logship.c) |
| `xtc_timer_release` | `xtc_loop.h` | stable | XTC_3.0 | [xtc_loop(3)]({{ '/reference/api/xtc_loop/' | relative_url }}) | deprecated: use xtc_timer_detach |
| `xtc_timer_set` | `xtc_loop.h` | stable | XTC_3.0 | [xtc_loop(3)]({{ '/reference/api/xtc_loop/' | relative_url }}) | [21_logship/logship.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/21_logship/logship.c) |
| `xtc_tls_by_fd` | `xtc_tls.h` | stable | XTC_3.0 | [xtc_tls(3)]({{ '/reference/api/xtc_tls/' | relative_url }}) | [29_tlsfront/tlsfront.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/29_tlsfront/tlsfront.c) |
| `xtc_tls_create` | `xtc_tls.h` | stable | XTC_3.0 | [xtc_tls(3)]({{ '/reference/api/xtc_tls/' | relative_url }}) | [29_tlsfront/tlsfront.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/29_tlsfront/tlsfront.c) |
| `xtc_tls_create_transport` | `xtc_tls.h` | stable | XTC_3.0 | [xtc_tls(3)]({{ '/reference/api/xtc_tls/' | relative_url }}) | [29_tlsfront/tlsfront.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/29_tlsfront/tlsfront.c) |
| `xtc_tls_ctx_create` | `xtc_tls.h` | stable | XTC_3.0 | [xtc_tls(3)]({{ '/reference/api/xtc_tls/' | relative_url }}) | [29_tlsfront/tlsfront.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/29_tlsfront/tlsfront.c) |
| `xtc_tls_ctx_destroy` | `xtc_tls.h` | stable | XTC_3.0 | [xtc_tls(3)]({{ '/reference/api/xtc_tls/' | relative_url }}) | [29_tlsfront/tlsfront.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/29_tlsfront/tlsfront.c) |
| `xtc_tls_ctx_set_sni_cb` | `xtc_tls.h` | stable | XTC_3.0 | [xtc_tls(3)]({{ '/reference/api/xtc_tls/' | relative_url }}) | [29_tlsfront/tlsfront.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/29_tlsfront/tlsfront.c) |
| `xtc_tls_ctx_set_ticket_keys` | `xtc_tls.h` | stable | XTC_3.0 | [xtc_tls(3)]({{ '/reference/api/xtc_tls/' | relative_url }}) | [29_tlsfront/tlsfront.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/29_tlsfront/tlsfront.c) |
| `xtc_tls_destroy` | `xtc_tls.h` | stable | XTC_3.0 | [xtc_tls(3)]({{ '/reference/api/xtc_tls/' | relative_url }}) | [29_tlsfront/tlsfront.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/29_tlsfront/tlsfront.c) |
| `xtc_tls_enable_ktls` | `xtc_tls.h` | stable | XTC_3.0 | [xtc_tls(3)]({{ '/reference/api/xtc_tls/' | relative_url }}) | [snippet 18_tls_sendfile.c](https://codeberg.org/gregburd/libxtc/src/branch/main/docs/_includes/snippets/18_tls_sendfile.c) |
| `xtc_tls_get_alpn_selected` | `xtc_tls.h` | stable | XTC_3.0 | [xtc_tls(3)]({{ '/reference/api/xtc_tls/' | relative_url }}) | [29_tlsfront/tlsfront.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/29_tlsfront/tlsfront.c) |
| `xtc_tls_get_cipher` | `xtc_tls.h` | stable | XTC_3.0 | [xtc_tls(3)]({{ '/reference/api/xtc_tls/' | relative_url }}) | [29_tlsfront/tlsfront.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/29_tlsfront/tlsfront.c) |
| `xtc_tls_get_cipher_bits` | `xtc_tls.h` | stable | XTC_3.0 | [xtc_tls(3)]({{ '/reference/api/xtc_tls/' | relative_url }}) | [29_tlsfront/tlsfront.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/29_tlsfront/tlsfront.c) |
| `xtc_tls_get_peer_common_name` | `xtc_tls.h` | stable | XTC_3.0 | [xtc_tls(3)]({{ '/reference/api/xtc_tls/' | relative_url }}) | [29_tlsfront/tlsfront.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/29_tlsfront/tlsfront.c) |
| `xtc_tls_get_peer_issuer_dn` | `xtc_tls.h` | stable | XTC_3.0 | [xtc_tls(3)]({{ '/reference/api/xtc_tls/' | relative_url }}) | [29_tlsfront/tlsfront.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/29_tlsfront/tlsfront.c) |
| `xtc_tls_get_peer_serial` | `xtc_tls.h` | stable | XTC_3.0 | [xtc_tls(3)]({{ '/reference/api/xtc_tls/' | relative_url }}) | [29_tlsfront/tlsfront.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/29_tlsfront/tlsfront.c) |
| `xtc_tls_get_peer_subject_dn` | `xtc_tls.h` | stable | XTC_3.0 | [xtc_tls(3)]({{ '/reference/api/xtc_tls/' | relative_url }}) | [29_tlsfront/tlsfront.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/29_tlsfront/tlsfront.c) |
| `xtc_tls_get_server_cert_hash` | `xtc_tls.h` | stable | XTC_3.0 | [xtc_tls(3)]({{ '/reference/api/xtc_tls/' | relative_url }}) | [29_tlsfront/tlsfront.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/29_tlsfront/tlsfront.c) |
| `xtc_tls_get_verify_error` | `xtc_tls.h` | stable | XTC_3.0 | [xtc_tls(3)]({{ '/reference/api/xtc_tls/' | relative_url }}) | [29_tlsfront/tlsfront.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/29_tlsfront/tlsfront.c) |
| `xtc_tls_get_version` | `xtc_tls.h` | stable | XTC_3.0 | [xtc_tls(3)]({{ '/reference/api/xtc_tls/' | relative_url }}) | [29_tlsfront/tlsfront.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/29_tlsfront/tlsfront.c) |
| `xtc_tls_handshake` | `xtc_tls.h` | stable | XTC_3.0 | [xtc_tls(3)]({{ '/reference/api/xtc_tls/' | relative_url }}) | [29_tlsfront/tlsfront.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/29_tlsfront/tlsfront.c) |
| `xtc_tls_handshake_deadline` | `xtc_tls.h` | stable | XTC_3.0 | [xtc_tls(3)]({{ '/reference/api/xtc_tls/' | relative_url }}) | [29_tlsfront/tlsfront.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/29_tlsfront/tlsfront.c) |
| `xtc_tls_has_peer_cert` | `xtc_tls.h` | stable | XTC_3.0 | [xtc_tls(3)]({{ '/reference/api/xtc_tls/' | relative_url }}) | [29_tlsfront/tlsfront.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/29_tlsfront/tlsfront.c) |
| `xtc_tls_ktls_active` | `xtc_tls.h` | stable | XTC_3.0 | [xtc_tls(3)]({{ '/reference/api/xtc_tls/' | relative_url }}) | [snippet 18_tls_sendfile.c](https://codeberg.org/gregburd/libxtc/src/branch/main/docs/_includes/snippets/18_tls_sendfile.c) |
| `xtc_tls_read` | `xtc_tls.h` | stable | XTC_3.0 | [xtc_tls(3)]({{ '/reference/api/xtc_tls/' | relative_url }}) | [29_tlsfront/tlsfront.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/29_tlsfront/tlsfront.c) |
| `xtc_tls_sendfile` | `xtc_tls.h` | stable | XTC_3.0 | [xtc_tls(3)]({{ '/reference/api/xtc_tls/' | relative_url }}) | [snippet 18_tls_sendfile.c](https://codeberg.org/gregburd/libxtc/src/branch/main/docs/_includes/snippets/18_tls_sendfile.c) |
| `xtc_tls_session_get` | `xtc_tls.h` | stable | XTC_3.0 | [xtc_tls(3)]({{ '/reference/api/xtc_tls/' | relative_url }}) | [29_tlsfront/tlsfront.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/29_tlsfront/tlsfront.c) |
| `xtc_tls_session_reused` | `xtc_tls.h` | stable | XTC_3.0 | [xtc_tls(3)]({{ '/reference/api/xtc_tls/' | relative_url }}) | [29_tlsfront/tlsfront.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/29_tlsfront/tlsfront.c) |
| `xtc_tls_session_set` | `xtc_tls.h` | stable | XTC_3.0 | [xtc_tls(3)]({{ '/reference/api/xtc_tls/' | relative_url }}) | [29_tlsfront/tlsfront.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/29_tlsfront/tlsfront.c) |
| `xtc_tls_set_hostname` | `xtc_tls.h` | stable | XTC_3.0 | [xtc_tls(3)]({{ '/reference/api/xtc_tls/' | relative_url }}) | [29_tlsfront/tlsfront.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/29_tlsfront/tlsfront.c) |
| `xtc_tls_shutdown` | `xtc_tls.h` | stable | XTC_3.0 | [xtc_tls(3)]({{ '/reference/api/xtc_tls/' | relative_url }}) | [29_tlsfront/tlsfront.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/29_tlsfront/tlsfront.c) |
| `xtc_tls_wants_read` | `xtc_tls.h` | stable | XTC_3.0 | [xtc_tls(3)]({{ '/reference/api/xtc_tls/' | relative_url }}) | [29_tlsfront/tlsfront.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/29_tlsfront/tlsfront.c) |
| `xtc_tls_wants_write` | `xtc_tls.h` | stable | XTC_3.0 | [xtc_tls(3)]({{ '/reference/api/xtc_tls/' | relative_url }}) | [29_tlsfront/tlsfront.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/29_tlsfront/tlsfront.c) |
| `xtc_tls_write` | `xtc_tls.h` | stable | XTC_3.0 | [xtc_tls(3)]({{ '/reference/api/xtc_tls/' | relative_url }}) | [29_tlsfront/tlsfront.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/29_tlsfront/tlsfront.c) |
| `xtc_tnt_io_send` | `xtc_tnt.h` | experimental | XTC_3.0 | [xtc_tnt(3)]({{ '/reference/api/xtc_tnt/' | relative_url }}) | [08_tnt/echo.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/08_tnt/echo.c) |
| `xtc_tnt_io_send_owned` | `xtc_tnt.h` | experimental | XTC_3.0 | [xtc_tnt(3)]({{ '/reference/api/xtc_tnt/' | relative_url }}) | [08_tnt/echo.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/08_tnt/echo.c) |
| `xtc_tnt_recv_take` | `xtc_tnt.h` | experimental | XTC_3.0 | [xtc_tnt(3)]({{ '/reference/api/xtc_tnt/' | relative_url }}) | [08_tnt/echo.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/08_tnt/echo.c) |
| `xtc_tnt_register_timer` | `xtc_tnt.h` | experimental | XTC_3.0 | [xtc_tnt(3)]({{ '/reference/api/xtc_tnt/' | relative_url }}) | [16_l2book/venue.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/16_l2book/venue.c) |
| `xtc_tnt_run` | `xtc_tnt.h` | experimental | XTC_3.0 | [xtc_tnt(3)]({{ '/reference/api/xtc_tnt/' | relative_url }}) | [08_tnt/echo.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/08_tnt/echo.c) |
| `xtc_tnt_scratch_arena` | `xtc_tnt.h` | experimental | XTC_3.0 | [xtc_tnt(3)]({{ '/reference/api/xtc_tnt/' | relative_url }}) | [08_tnt/echo.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/08_tnt/echo.c) |
| `xtc_tnt_self` | `xtc_tnt.h` | experimental | XTC_3.0 | [xtc_tnt(3)]({{ '/reference/api/xtc_tnt/' | relative_url }}) | [08_tnt/echo.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/08_tnt/echo.c) |
| `xtc_tnt_send` | `xtc_tnt.h` | experimental | XTC_3.0 | [xtc_tnt(3)]({{ '/reference/api/xtc_tnt/' | relative_url }}) | [08_tnt/echo.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/08_tnt/echo.c) |
| `xtc_tnt_send_from` | `xtc_tnt.h` | experimental | XTC_3.0 | [xtc_tnt(3)]({{ '/reference/api/xtc_tnt/' | relative_url }}) | [16_l2book/venue.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/16_l2book/venue.c) |
| `xtc_tnt_shard_id` | `xtc_tnt.h` | experimental | XTC_3.0 | [xtc_tnt(3)]({{ '/reference/api/xtc_tnt/' | relative_url }}) | [08_tnt/echo.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/08_tnt/echo.c) |
| `xtc_tnt_spawn` | `xtc_tnt.h` | experimental | XTC_3.0 | [xtc_tnt(3)]({{ '/reference/api/xtc_tnt/' | relative_url }}) | [08_tnt/echo.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/08_tnt/echo.c) |
| `xtc_tnt_spawn_on` | `xtc_tnt.h` | experimental | XTC_3.0 | [xtc_tnt(3)]({{ '/reference/api/xtc_tnt/' | relative_url }}) | [08_tnt/echo.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/08_tnt/echo.c) |
| `xtc_tnt_start` | `xtc_tnt.h` | experimental | XTC_3.0 | [xtc_tnt(3)]({{ '/reference/api/xtc_tnt/' | relative_url }}) | deprecated: use xtc_tnt_run |
| `xtc_tnt_stop` | `xtc_tnt.h` | experimental | XTC_3.0 | [xtc_tnt(3)]({{ '/reference/api/xtc_tnt/' | relative_url }}) | [08_tnt/echo.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/08_tnt/echo.c) |
| `xtc_tnt_submit_close` | `xtc_tnt.h` | experimental | XTC_3.0 | [xtc_tnt(3)]({{ '/reference/api/xtc_tnt/' | relative_url }}) | [08_tnt/echo.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/08_tnt/echo.c) |
| `xtc_tnt_submit_recv` | `xtc_tnt.h` | experimental | XTC_3.0 | [xtc_tnt(3)]({{ '/reference/api/xtc_tnt/' | relative_url }}) | [08_tnt/echo.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/08_tnt/echo.c) |
| `xtc_topology` | `xtc_thread.h` | experimental | XTC_3.0 | [xtc_thread(3)]({{ '/reference/api/xtc_thread/' | relative_url }}) | [36_compute/offload.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/36_compute/offload.c) |
| `xtc_trace_causal_dump` | `xtc_trace.h` | stable | XTC_3.0 | [xtc_trace(3)]({{ '/reference/api/xtc_trace/' | relative_url }}) | [snippet 08_causal_trace.c](https://codeberg.org/gregburd/libxtc/src/branch/main/docs/_includes/snippets/08_causal_trace.c) |
| `xtc_trace_causal_enable` | `xtc_trace.h` | stable | XTC_3.0 | [xtc_trace(3)]({{ '/reference/api/xtc_trace/' | relative_url }}) | [03_supervised_app.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/03_supervised_app.c) |
| `xtc_trace_dump` | `xtc_trace.h` | stable | XTC_3.0 | [xtc_trace(3)]({{ '/reference/api/xtc_trace/' | relative_url }}) | [34_observe/observe.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/34_observe/observe.c) |
| `xtc_trace_enable` | `xtc_trace.h` | stable | XTC_3.0 | [xtc_trace(3)]({{ '/reference/api/xtc_trace/' | relative_url }}) | [34_observe/observe.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/34_observe/observe.c) |
| `xtc_trace_reset` | `xtc_trace.h` | stable | XTC_3.0 | [xtc_trace(3)]({{ '/reference/api/xtc_trace/' | relative_url }}) | [34_observe/observe.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/34_observe/observe.c) |
| `xtc_tuning_check` | `xtc_stats.h` | stable | XTC_3.0 | [xtc_stats(3)]({{ '/reference/api/xtc_stats/' | relative_url }}) | deprecated: use xtc_runtime_tuning_check |
| `xtc_uncancelable` | `xtc_proc.h` | stable | XTC_3.0 | [xtc_scope(3)]({{ '/reference/api/xtc_scope/' | relative_url }}) | [03_supervised_app.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/03_supervised_app.c) |
| `xtc_unlink` | `xtc_proc.h` | stable | XTC_3.0 | [xtc_proc(3)]({{ '/reference/api/xtc_proc/' | relative_url }}) | [24_sessions/sessions.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/24_sessions/sessions.c) |
| `xtc_version_components` | `xtc_base.h` | stable | XTC_3.0 | [xtc_version_components(3)]({{ '/reference/api/xtc_version_components/' | relative_url }}) | [33_confd/confd.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/33_confd/confd.c) |
| `xtc_version_string` | `xtc_base.h` | stable | XTC_3.0 | [xtc_version_string(3)]({{ '/reference/api/xtc_version_string/' | relative_url }}) | [33_confd/confd.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/33_confd/confd.c) |
| `xtc_waker_wake` | `xtc_loop.h` | stable | XTC_3.0 | [xtc_loop(3)]({{ '/reference/api/xtc_loop/' | relative_url }}) | [21_logship/logship.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/21_logship/logship.c) |
| `xtc_xlink` | `xtc_xproc.h` | stable | XTC_3.0 | [xtc_xproc(3)]({{ '/reference/api/xtc_xproc/' | relative_url }}) | deprecated: use xtc_xproc_link |
| `xtc_xmonitor` | `xtc_xproc.h` | stable | XTC_3.0 | [xtc_xproc(3)]({{ '/reference/api/xtc_xproc/' | relative_url }}) | deprecated: use xtc_xproc_monitor |
| `xtc_xproc_child_body` | `xtc_xproc.h` | stable | XTC_3.0 | [xtc_xproc(3)]({{ '/reference/api/xtc_xproc/' | relative_url }}) | [30_sandbox/ocrd.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/30_sandbox/ocrd.c) |
| `xtc_xproc_child_main` | `xtc_xproc.h` | stable | XTC_3.0 | [xtc_xproc(3)]({{ '/reference/api/xtc_xproc/' | relative_url }}) | [30_sandbox/sandbox.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/30_sandbox/sandbox.c) |
| `xtc_xproc_destroy` | `xtc_xproc.h` | stable | XTC_3.0 | [xtc_xproc(3)]({{ '/reference/api/xtc_xproc/' | relative_url }}) | [30_sandbox/sandbox.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/30_sandbox/sandbox.c) |
| `xtc_xproc_link` | `xtc_xproc.h` | stable | XTC_3.0 | [xtc_xproc(3)]({{ '/reference/api/xtc_xproc/' | relative_url }}) | [30_sandbox/sandbox.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/30_sandbox/sandbox.c) |
| `xtc_xproc_monitor` | `xtc_xproc.h` | stable | XTC_3.0 | [xtc_xproc(3)]({{ '/reference/api/xtc_xproc/' | relative_url }}) | [30_sandbox/sandbox.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/30_sandbox/sandbox.c) |
| `xtc_xproc_os_pid` | `xtc_xproc.h` | stable | XTC_3.0 | [xtc_xproc(3)]({{ '/reference/api/xtc_xproc/' | relative_url }}) | [30_sandbox/sandbox.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/30_sandbox/sandbox.c) |
| `xtc_xproc_parent_send` | `xtc_xproc.h` | stable | XTC_3.0 | [xtc_xproc(3)]({{ '/reference/api/xtc_xproc/' | relative_url }}) | [30_sandbox/ocrd.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/30_sandbox/ocrd.c) |
| `xtc_xproc_parent_send_fd` | `xtc_xproc.h` | stable | XTC_3.0 | [xtc_xproc(3)]({{ '/reference/api/xtc_xproc/' | relative_url }}) | [30_sandbox/sandbox.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/30_sandbox/sandbox.c) |
| `xtc_xproc_recv_from` | `xtc_xproc.h` | stable | XTC_3.0 | [xtc_xproc(3)]({{ '/reference/api/xtc_xproc/' | relative_url }}) | [30_sandbox/sandbox.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/30_sandbox/sandbox.c) |
| `xtc_xproc_register_entry` | `xtc_xproc.h` | stable | XTC_3.0 | [xtc_xproc(3)]({{ '/reference/api/xtc_xproc/' | relative_url }}) | [30_sandbox/ocrd.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/30_sandbox/ocrd.c) |
| `xtc_xproc_send` | `xtc_xproc.h` | stable | XTC_3.0 | [xtc_xproc(3)]({{ '/reference/api/xtc_xproc/' | relative_url }}) | [30_sandbox/sandbox.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/30_sandbox/sandbox.c) |
| `xtc_xproc_send_fd` | `xtc_xproc.h` | stable | XTC_3.0 | [xtc_xproc(3)]({{ '/reference/api/xtc_xproc/' | relative_url }}) | [30_sandbox/sandbox.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/30_sandbox/sandbox.c) |
| `xtc_xproc_spawn` | `xtc_xproc.h` | stable | XTC_3.0 | [xtc_xproc(3)]({{ '/reference/api/xtc_xproc/' | relative_url }}) | [30_sandbox/sandbox.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/30_sandbox/sandbox.c) |
| `xtc_xproc_spawn_entry` | `xtc_xproc.h` | stable | XTC_3.0 | [xtc_xproc(3)]({{ '/reference/api/xtc_xproc/' | relative_url }}) | [30_sandbox/sandbox.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/30_sandbox/sandbox.c) |
| `xtc_xproc_win_child_maybe` | `xtc_xproc.h` | stable | XTC_3.0 | [xtc_xproc(3)]({{ '/reference/api/xtc_xproc/' | relative_url }}) | [30_sandbox/ocrd.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/30_sandbox/ocrd.c) |
| `xtc_xsend` | `xtc_xproc.h` | stable | XTC_3.0 | [xtc_xproc(3)]({{ '/reference/api/xtc_xproc/' | relative_url }}) | deprecated: use xtc_xproc_send |
| `xtc_xspawn` | `xtc_xproc.h` | stable | XTC_3.0 | [xtc_xproc(3)]({{ '/reference/api/xtc_xproc/' | relative_url }}) | deprecated: use xtc_xproc_spawn |
| `xtc_xspawn_entry` | `xtc_xproc.h` | stable | XTC_3.0 | [xtc_xproc(3)]({{ '/reference/api/xtc_xproc/' | relative_url }}) | deprecated: use xtc_xproc_spawn_entry |
| `xtc_yield` | `xtc_async.h` | stable | XTC_3.0 | [xtc_async(3)]({{ '/reference/api/xtc_async/' | relative_url }}) | [01_hello_async.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/01_hello_async.c) |
| `xtc_yield_check` | `xtc_async.h` | stable | XTC_3.0 | [xtc_async(3)]({{ '/reference/api/xtc_async/' | relative_url }}) | [23_quorum/quorum.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/23_quorum/quorum.c) |
| `xtc_yield_due_count` | `xtc_async.h` | stable | XTC_3.0 | [xtc_async(3)]({{ '/reference/api/xtc_async/' | relative_url }}) | [23_quorum/quorum.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/23_quorum/quorum.c) |
| `xtc_yield_if_due` | `xtc_async.h` | stable | XTC_3.0 | [xtc_async(3)]({{ '/reference/api/xtc_async/' | relative_url }}) | [23_quorum/quorum.c](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/23_quorum/quorum.c) |
| `xtc_yield_set_budget` | `xtc_async.h` | stable | XTC_3.0 | [xtc_async(3)]({{ '/reference/api/xtc_async/' | relative_url }}) | deprecated: use xtc_loop_set_yield_budget |

<!-- api-index:end -->
