---
title: The public API
parent: Reference
nav_order: 3
lede: >-
  The shape of the public xtc_* surface.
permalink: /reference/api/
---
This document is the reference for every public xtc symbol.  The
authoritative declarations live in
[`../src/inc/xtc_base.h`](https://codeberg.org/gregburd/libxtc/src/branch/main/src/inc/xtc_base.h); this document is the
human-readable counterpart, kept in sync by the discipline that
every entry here corresponds to a man page in `../man/man3/`
(a coverage gate enforces it).

## M0 surface

The M0 milestone exposes only the version and error-string API.
Real concurrency primitives appear in M1+.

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
ABI level gives the SONAME (`libxtc.so.2`) and the newest symbol node
(`XTC_2.4`).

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

- **Return contract.** Functions return `int` with `0` on success
  and a negative `XTC_E_*` on error.  Out-parameters are written
  only on success (the M0 version of `xtc_version_components`
  formalises this -- every other public function in xtc follows the
  same shape).
- **Static-pointer functions** (`xtc_version_string`,
  `xtc_strerror`) return pointers the caller must not free.  They point
  at immutable storage, except `xtc_strerror` for a system-band code,
  which writes a per-thread buffer that stays valid until the thread's
  next `xtc_strerror` call.
- **No `errno` reliance.**  A caller never reads `errno` to learn why
  a call failed: the return code says.
- **No globals visible to users.**  Even the version macros are
  expanded at compile time into the consumer's translation unit;
  there is no `xtc_version` variable.

## Adding a public function

The project discipline for a new public symbol:

1. Declare the function in its public header (`src/inc/xtc_base.h` or the
   module's `xtc_*.h`); for modules that use `PUBLIC:` markers, add the
   marker so `dist/s_include` regenerates the `*_ext.h`.
2. Implement it in `src/<file>.c`.
3. Add a man page at `man/man3/<name>.3` documenting parameters
   and return value (lints in `test/m0/test_man_*.sh` enforce both) --
   this is what makes it appear in the generated API reference.
4. Wire its test into the suite; write the test before the
   implementation, verify it fails, then passes.

## See also

- [`ARCHITECTURE.md`]({{ '/reference/architecture/' | relative_url }}) -- the layered design.
- [`abi-stability.md`]({{ '/reference/abi-stability/' | relative_url }}) -- what we promise across
  versions.
- `xtc(7)` -- man-page overview.
- [Testing]({{ '/testing/' | relative_url }}) -- how the claims here are verified.
