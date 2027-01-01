#!/usr/bin/env python3
# Copyright (c) 2026, The XTC Project
# Use of this source code is governed by the ISC License.
#
# dist/mkamalgamation.py
#
#       Generate the single-file amalgamation: xtc.h (the full public
#       API) and xtc.c (the entire library in one translation unit),
#       SQLite-style, so a project can drop the two files into its tree
#       and build xtc with no separate library.
#
#       Algorithm: depth-first inline of local ("...") includes, with a
#       per-guard "already emitted" set so each header appears once;
#       system (<...>) includes are hoisted, de-duplicated, to the top.
#       Public headers form xtc.h; the internal headers plus every
#       library .c form xtc.c.  Exactly one coroutine substrate
#       (ucontext) is included -- the portable drop-in default.
#
#       Version block: the ABI level from dist/version.in, the release
#       name from dist/release_name.sh (XTC_VERSION_STRING), plus git
#       (exact tag, nearest tag, short and long commit hash, and an
#       optional qualifier such as -rc1).
#
#       Debug #line remapping: by default the amalgamation reports its
#       own file/line.  When built with -DDEBUG and
#       -DXTC_RELATIVE_LOC=<path-from-amalgamation-to-libxtc-root>, each
#       original file's body is prefixed with a #line directive that
#       points debug info at the original source under XTC_RELATIVE_LOC
#       (e.g. a git submodule at ../contrib/libxtc), not at the
#       amalgamation.  The path is built with token-paste stringize
#       (#line N XTC__STR(XTC_RELATIVE_LOC/rel/path)), which gcc and
#       clang accept as a single string literal.

import argparse
import os
import re
import subprocess
import sys

INC_LOCAL = re.compile(r'^[ \t]*#[ \t]*include[ \t]+"([^"]+)"')
INC_SYS   = re.compile(r'^[ \t]*#[ \t]*include[ \t]+<([^>]+)>')


def git(root, *args):
    try:
        out = subprocess.check_output(["git", *args], cwd=root,
                                      stderr=subprocess.DEVNULL)
        return out.decode().strip()
    except Exception:
        return ""


def find_header(name, search_dirs):
    for d in search_dirs:
        p = os.path.join(d, name)
        if os.path.isfile(p):
            return p
    return None


class Amalgamator:
    def __init__(self, root):
        self.root = root
        self.incdir = os.path.join(root, "src", "inc")
        self.search = [self.incdir]
        self.emitted = set()      # local header basenames already inlined
        self.sysincs = []         # ordered, de-duplicated <...> includes
        self.sysseen = set()

    def relpath(self, path):
        return os.path.relpath(os.path.abspath(path), self.root)

    def _line_directive(self, path):
        # Under the debug-remap macro, point this file's body at the
        # original source beneath XTC_RELATIVE_LOC.  When the macro is
        # off (the default), emit nothing: the body keeps the
        # amalgamation's own physical line numbering, so diagnostics
        # and debug info refer to xtc.c -- the file the consumer ships.
        rel = self.relpath(path)
        return ("#ifdef XTC__AMALG_REMAP\n"
                "#line 1 XTC__STR(XTC_RELATIVE_LOC/%s)\n"
                "#endif\n" % rel)

    def inline(self, path, out, follow_local=True):
        """Append `path`'s body to out[], inlining local includes
        depth-first and hoisting system includes.  Each header is
        emitted at most once (keyed by basename)."""
        base = os.path.basename(path)
        if base in self.emitted:
            return
        self.emitted.add(base)

        body = []
        with open(path) as f:
            for raw in f:
                m = INC_LOCAL.match(raw)
                if m:
                    dep = find_header(m.group(1), self.search)
                    if dep is not None and follow_local:
                        # Inline the dependency first (its content lands
                        # before ours), then drop this #include line.
                        self.inline(dep, out)
                        continue
                    if dep is not None:
                        continue   # known local header: drop, inlined elsewhere
                    # Unknown local include: keep verbatim.
                    body.append(raw)
                    continue
                ms = INC_SYS.match(raw)
                if ms:
                    # Keep system includes in place: hoisting them would
                    # pull conditionally-guarded ones (<intrin.h> under
                    # _MSC_VER, <windows.h> under _WIN32, ...) out of
                    # their #if context.  Duplicates are harmless thanks
                    # to the headers' own include guards.
                    body.append(raw)
                    continue
                body.append(raw)

        out.append(self._line_directive(path))
        out.extend(body)
        # Under remap, the next inlined file's own #line re-anchors
        # attribution; in the default build no #line was emitted, so
        # physical line numbering of the amalgamation simply continues.


def version_defines(root, qualifier):
    ver = open(os.path.join(root, "dist", "version.in")).read().strip()
    m = re.match(r"(\d+)\.(\d+)\.(\d+)(.*)", ver)
    if not m:
        major = minor = patch = "0"
        extra = ""
    else:
        major, minor, patch, extra = m.groups()
    qual = qualifier if qualifier else extra.lstrip("-")
    # A development release names itself in dist/release.in; only then
    # is sh needed, so an LTS tree still amalgamates without one.
    name = "%s.%s.%s" % (major, minor, patch)
    if os.path.exists(os.path.join(root, "dist", "release.in")):
        name = subprocess.check_output(
            ["sh", os.path.join(root, "dist", "release_name.sh"),
             os.path.join(root, "dist")]).decode().strip()
    short = git(root, "rev-parse", "--short", "HEAD")
    longh = git(root, "rev-parse", "HEAD")
    exact = git(root, "describe", "--tags", "--exact-match")
    nearest = git(root, "describe", "--tags", "--abbrev=0")
    full = "%s%s" % (name, ("-" + qual) if qual else "")
    L = []
    L.append("/* --- amalgamation version identity (generated) --- */\n")
    L.append("#define XTC_VERSION_MAJOR %s\n" % major)
    L.append("#define XTC_VERSION_MINOR %s\n" % minor)
    L.append("#define XTC_VERSION_PATCH %s\n" % patch)
    L.append("#define XTC_VERSION_QUALIFIER \"%s\"\n" % qual)
    L.append("#define XTC_VERSION_STRING \"%s\"\n" % full)
    L.append("#define XTC_VERSION_COMMIT_SHORT \"%s\"\n" % short)
    L.append("#define XTC_VERSION_COMMIT_LONG \"%s\"\n" % longh)
    L.append("#define XTC_VERSION_TAG \"%s\"\n" % exact)
    L.append("#define XTC_VERSION_TAG_NEAREST \"%s\"\n" % nearest)
    L.append("#define XTC_AMALGAMATION 1\n")
    return "".join(L), full, short


REMAP_PROLOGUE = """\
/* Feature macros before ANY system header: the amalgamation hoists every
 * system #include to the top, ahead of xtc_int.h's own feature block, so
 * on illumos/Solaris (whose libc ignores _GNU_SOURCE/_DEFAULT_SOURCE)
 * clock_gettime, nanosleep and friends were undeclared under -std=c11. */
#if (defined(__sun) || defined(__illumos__)) && !defined(__EXTENSIONS__)
# define __EXTENSIONS__ 1
#endif
/* And the standard level xtc_int.h asks for, here too: illumos latches it
 * in <sys/feature_tests.h> at the FIRST system header, so a later
 * _POSIX_C_SOURCE (os_time.c's, inlined below) comes too late, and without
 * _XPG4_2 struct msghdr has no msg_control and CMSG_* are undeclared,
 * which the fd-passing frame code needs. */
#if (defined(__sun) || defined(__illumos__)) && !defined(_XOPEN_SOURCE)
# define _XOPEN_SOURCE 700
#endif

/* Debug #line remapping (see dist/mkamalgamation.py header comment).
 * Build with -DDEBUG -DXTC_RELATIVE_LOC=<rel-path-to-libxtc-root> to
 * point debug info at the original sources instead of this file. */
#if defined(DEBUG) && defined(XTC_RELATIVE_LOC)
# define XTC__STR2(x) #x
# define XTC__STR(x) XTC__STR2(x)
# define XTC__AMALG_REMAP 1
#endif

/* I/O backend selection.  The non-amalgamated build gets this from
 * configure (xtc_config.h); the drop-in amalgamation picks a sensible
 * default per platform unless the consumer pre-defines one.  Override
 * by compiling with e.g. -DXTC_IO_BACKEND_EPOLL. */
#if !defined(XTC_IO_BACKEND_POLL) && !defined(XTC_IO_BACKEND_EPOLL) && \\
    !defined(XTC_IO_BACKEND_URING) && !defined(XTC_IO_BACKEND_KQUEUE) && \\
    !defined(XTC_IO_BACKEND_IOCP) && !defined(XTC_IO_BACKEND_SOLARIS) && \\
    !defined(XTC_IO_BACKEND_AIX) && !defined(XTC_IO_BACKEND_SELECT)
# if defined(__linux__)
#  define XTC_IO_BACKEND_EPOLL 1
# elif defined(__APPLE__) || defined(__FreeBSD__) || defined(__NetBSD__) || \\
       defined(__OpenBSD__) || defined(__DragonFly__)
#  define XTC_IO_BACKEND_KQUEUE 1
# elif defined(_WIN32)
#  define XTC_IO_BACKEND_IOCP 1
# elif defined(__sun)
#  define XTC_IO_BACKEND_SOLARIS 1
# elif defined(_AIX)
#  define XTC_IO_BACKEND_AIX 1
# else
#  define XTC_IO_BACKEND_POLL 1
# endif
#endif

/* ucontext is the amalgamation's coroutine substrate (coro_uctx.c).
 * The single-file amalgamation CANNOT use the fctx substrate, because
 * fctx needs the hand-written assembly in src/os/asm/fctx_*.S, which a
 * pure-.c amalgamation does not carry.  ucontext is therefore mandatory
 * for the amalgamation.  Define it unless the consumer is on a platform
 * we know lacks it (Windows -- which uses fibers, handled separately).
 * On a non-glibc Linux libc (notably musl, which omits swapcontext/
 * getcontext/makecontext) neither substrate is available to the
 * amalgamation, so we emit a clear error pointing at the library build,
 * which DOES support musl via fctx (configure leaves XTC_HAVE_UCONTEXT
 * undefined there and links fctx_*.S).
 *
 * __GLIBC__ is defined by the libc's feature headers, not by the
 * compiler, so pull in <limits.h> (always present, no side effects)
 * first to make the macro visible before we test it. */
#if defined(__linux__)
# include <limits.h>
#endif
#if defined(__linux__) && !defined(__GLIBC__) && !defined(_WIN32) && \
    !defined(XTC_HAVE_UCONTEXT)
# error "The single-file xtc amalgamation requires ucontext, which this \
libc (e.g. musl) lacks; build the library normally instead -- the \
library build supports musl via the fctx coroutine substrate.  (Define \
XTC_HAVE_UCONTEXT yourself only if you know your libc provides it.)"
#endif
#if !defined(XTC_HAVE_UCONTEXT) && !defined(_WIN32) && !defined(XTC_NO_UCONTEXT)
# define XTC_HAVE_UCONTEXT 1
#endif
"""


def public_headers(incdir):
    # Headers that make up the amalgamated xtc.h.  This is the full
    # usable surface, not just the strict public API: a single-file
    # vendoring exposes everything the library offers, and real
    # consumers (e.g. the examples) legitimately use the internal
    # helpers -- xtc_recv's own contract says callers free the
    # delivered buffer with __os_free.  So we include xtc_int.h, which
    # pulls the os_* helper headers (alloc/atomic/time/thread/cpu).
    # The deep runtime internals (loop_int.h, coro_int.h, deque.h,
    # io_int.h) stay in xtc.c only -- consumers treat xtc_loop_t and
    # friends as opaque.
    #
    # xtc.h goes first: inlining it inlines the base header and every
    # stable header in the installed umbrella's own order.  inline()
    # follows an #include whatever #if it sits under, so the
    # experimental headers xtc.h gates on XTC_EXPERIMENTAL come in there
    # too: the amalgamated xtc.h is the installed one with
    # XTC_EXPERIMENTAL defined, plus the internal helpers below.
    names = sorted(n for n in os.listdir(incdir)
                   if n.startswith("xtc_") and n.endswith(".h")
                   and n not in ("xtc_int.h", "xtc_ext.h",
                                 # probe macros: internal, so they go
                                 # into xtc.c, not the consumer's xtc.h
                                 "xtc_probes.h"))
    out = []
    if os.path.isfile(os.path.join(incdir, "xtc.h")):
        out.append("xtc.h")
    # xtc_int.h after the umbrella, so its macros and the os_*
    # declarations are visible to the uninstalled headers that follow.
    if os.path.isfile(os.path.join(incdir, "xtc_int.h")):
        out.append("xtc_int.h")
    out.extend(names)
    return out


def lib_sources(root):
    # Parse LIB_SRCS from dist/Makefile.in, keep .c (drop .S asm: the
    # amalgamation is C-only and uses the ucontext substrate), and drop
    # the non-ucontext coroutine substrates so exactly one is included.
    mk = open(os.path.join(root, "dist", "Makefile.in")).read()
    m = re.search(r"LIB_SRCS\s*=(.*?)\n\n", mk, re.S)
    srcs = re.findall(r"src/[^\s\\]+\.c", m.group(1))
    keep = []
    for s in srcs:
        b = os.path.basename(s)
        if b in ("coro_fctx.c", "coro_winfiber.c"):
            continue   # amalgamation uses coro_uctx.c (ucontext)
        keep.append(os.path.join(root, s))
    return keep


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--root", default=os.path.join(
        os.path.dirname(os.path.abspath(__file__)), ".."))
    ap.add_argument("--out", default=None,
                    help="output directory (default: <root>/amalgamation)")
    ap.add_argument("--qualifier", default="",
                    help="version qualifier, e.g. rc1")
    args = ap.parse_args()

    root = os.path.abspath(args.root)
    outdir = args.out or os.path.join(root, "amalgamation")
    os.makedirs(outdir, exist_ok=True)
    incdir = os.path.join(root, "src", "inc")

    vdefs, vfull, vshort = version_defines(root, args.qualifier)

    # ---- xtc.h ----
    amh = Amalgamator(root)
    body = []
    for h in public_headers(incdir):
        amh.inline(os.path.join(incdir, h), body)
    hdr = []
    hdr.append("/* xtc.h -- libxtc %s (%s) amalgamated public API.\n"
               " * Generated by dist/mkamalgamation.py; do not edit.\n"
               " */\n" % (vfull, vshort))
    hdr.append("#ifndef XTC_AMALGAMATION_H\n#define XTC_AMALGAMATION_H\n\n")
    hdr.append(REMAP_PROLOGUE + "\n")
    hdr.append(vdefs + "\n")
    hdr.append("".join(amh.sysincs) + "\n")
    hdr.append("".join(body))
    hdr.append("\n#endif /* XTC_AMALGAMATION_H */\n")
    with open(os.path.join(outdir, "xtc.h"), "w") as f:
        f.write("".join(hdr))

    # ---- xtc.c ----
    amc = Amalgamator(root)
    # xtc.c includes xtc.h, so every header xtc.h already inlined must
    # not be re-inlined here.  Seed amc's emitted set with the FULL set
    # xtc.h emitted (amh.emitted), which includes the os_* helpers
    # pulled transitively via xtc_int.h -- not just the root list.
    amc.emitted |= amh.emitted
    cbody = []
    srcs = lib_sources(root)
    for s in srcs:
        amc.inline(s, cbody)     # internal headers get inlined on demand
    cf = []
    cf.append("/* xtc.c -- libxtc %s (%s) amalgamated implementation.\n"
              " * Generated by dist/mkamalgamation.py; do not edit.\n"
              " */\n" % (vfull, vshort))
    # configure's AC_SYS_LARGEFILE for a build that has no configure: in
    # xtc.c only, since xtc.h must not change its includer's off_t.
    cf.append("#if !defined(_WIN32) && !defined(_FILE_OFFSET_BITS)\n"
              "# define _FILE_OFFSET_BITS 64\n#endif\n\n")
    cf.append("#include \"xtc.h\"\n\n")
    # System includes the .c bodies need, hoisted + de-duplicated.
    cf.append("".join(amc.sysincs) + "\n")
    cf.append("".join(cbody))
    with open(os.path.join(outdir, "xtc.c"), "w") as f:
        f.write("".join(cf))

    # ---- forwarding stub headers ----
    # So a consumer that #includes individual module headers
    # (xtc_app.h, xtc_io.h, xtc_int.h, ...) builds unchanged against
    # the amalgamation: each stub just pulls in the single xtc.h.
    stub_dir = os.path.join(outdir, "include")
    os.makedirs(stub_dir, exist_ok=True)
    # Only stub the headers whose content xtc.h actually contains
    # (amh.emitted -- the public API + xtc_int.h + the os_* helpers).
    # The deep runtime internals (loop_int.h, coro_int.h, ...) are not
    # in xtc.h, so we do not pretend to forward them.
    stub_names = sorted(n for n in amh.emitted if n != "xtc.h")
    for n in stub_names:
        guard = "XTC_AMALG_STUB_" + re.sub(r"[^A-Za-z0-9]", "_", n).upper()
        with open(os.path.join(stub_dir, n), "w") as f:
            f.write("#ifndef %s\n#define %s\n"
                    "/* Amalgamation forwarding stub: the real content\n"
                    " * lives in the single-file xtc.h. */\n"
                    "#include \"xtc.h\"\n"
                    "#endif\n" % (guard, guard))
    # xtc.h itself, copied into include/ too, so -Iinclude alone works.
    import shutil
    shutil.copy(os.path.join(outdir, "xtc.h"),
                os.path.join(stub_dir, "xtc.h"))

    print("wrote %s/xtc.h and %s/xtc.c (version %s, commit %s)"
          % (outdir, outdir, vfull, vshort))
    print("  sources: %d .c files; public headers: %d; stub headers: %d"
          % (len(srcs), len(public_headers(incdir)), len(stub_names)))


if __name__ == "__main__":
    main()
