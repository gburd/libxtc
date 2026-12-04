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
[`../src/inc/xtc.h`](https://codeberg.org/gregburd/libxtc/src/branch/main/src/inc/xtc.h); this document is the
human-readable counterpart, kept in sync by the discipline that
every entry here corresponds to a man page in `../man/man3/`
(a coverage gate enforces it).

## M0 surface

The M0 milestone exposes only the version and error-string API.
Real concurrency primitives appear in M1+.

### Library version

```c
const char *xtc_version_string(void);
int         xtc_version_components(int *major, int *minor, int *patch);
```

`xtc_version_string` returns a NUL-terminated SemVer 2.0 string
(e.g. `"0.0.1-m0"`).  The pointer is to static storage.

`xtc_version_components` writes the three numeric components into
the caller's integers and returns `XTC_OK`.  Any `NULL` argument
returns `XTC_E_INVAL` without modifying outputs.

The string and the components always agree on the leading
`MAJOR.MINOR.PATCH` triple.

See `xtc_version_string(3)`, `xtc_version_components(3)`.

### Error codes and messages

```c
typedef enum xtc_err {
    XTC_OK         =  0,
    XTC_E_INVAL    = -1,    /* invalid argument */
    XTC_E_NOMEM    = -2,    /* out of memory */
    XTC_E_NOSYS    = -3,    /* not implemented on this platform */
    XTC_E_RANGE    = -4,    /* numeric out of range */
    XTC_E_AGAIN    = -5,    /* try again later */
    XTC_E_INTERNAL = -6     /* invariant violation; bug */
} xtc_err_t;

const char *xtc_strerror(int xtc_err);
```

`xtc_strerror` returns a stable English description.  Codes outside
the known set return `"unknown"`; the function never returns NULL.

The exact message text for known codes is part of the API contract
and changes only on a major version bump.  See
[`abi-stability.md`]({{ '/reference/abi-stability/' | relative_url }}).

See `xtc_strerror(3)`.

### Compile-time version macros

```c
XTC_VERSION_STRING   /* "2.1.11" */
XTC_VERSION_MAJOR    /* 2 */
XTC_VERSION_MINOR    /* 1 */
XTC_VERSION_PATCH    /* 11 */
```

These come from the installed `xtc_version.h`, which `xtc.h` includes
and the build generates from `dist/version.in`.  It also names the
build's TLS backend (`XTC_TLS_BACKEND_*`), its I/O backend
(`XTC_IO_BACKEND_*`) and `XTC_HAVE_UCONTEXT`.

## Conventions

- **Return contract.** Functions return `int` with `0` on success
  and a negative `XTC_E_*` on error.  Out-parameters are written
  only on success (the M0 version of `xtc_version_components`
  formalises this -- every other public function in xtc follows the
  same shape).
- **Static-pointer functions** (`xtc_version_string`,
  `xtc_strerror`) return pointers to immutable storage; the caller
  must not free them.
- **No `errno` reliance.**  The L0 `__os_errno` layer translates
  `errno` and `GetLastError` into `XTC_E_*` codes.  Above L0 no
  function reads `errno`.
- **No globals visible to users.**  Even the version macros are
  expanded at compile time into the consumer's translation unit;
  there is no `xtc_version` variable.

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

## See also

- [`ARCHITECTURE.md`]({{ '/reference/architecture/' | relative_url }}) -- the layered design.
- [`abi-stability.md`]({{ '/reference/abi-stability/' | relative_url }}) -- what we promise across
  versions.
- `xtc(7)` -- man-page overview.
- [Testing]({{ '/testing/' | relative_url }}) -- how the claims here are verified.
