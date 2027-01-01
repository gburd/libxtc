# XTC -- Process this file with autoconf to produce a configure script.
#
# Copyright (c) 2026, The XTC Project
# Use of this source code is governed by the ISC License.

AC_INIT([xtc],
	m4_esyscmd_s([cat ../dist/version.in 2>/dev/null || echo 0.0.0]),
	[https://github.com/gburd/xtc/issues],
	[xtc])
AC_CONFIG_SRCDIR([../src/xtc_version.c])
AC_CONFIG_AUX_DIR([.])
AC_CONFIG_HEADERS([xtc_config.h:../dist/xtc_config.h.in])

AC_LANG([C])
AC_CANONICAL_HOST

# -------------------------------------------------------------------------
# Out-of-source build is mandatory (test/m0/test_oos_enforced.sh).
# -------------------------------------------------------------------------
AC_MSG_CHECKING([for an out-of-source build])
abs_srcdir=`(cd "$srcdir" && pwd)`
abs_projroot=`(cd "$srcdir/.." && pwd)`
abs_builddir=`pwd`
case "$abs_builddir" in
  "$abs_projroot") AC_MSG_ERROR([dnl
xtc must not be configured in the source root.
Create a build directory and run configure from inside it, e.g.:
    mkdir build_unix && cd build_unix && ../dist/configure])
    ;;
  "$abs_srcdir") AC_MSG_ERROR([dnl
xtc must not be configured inside dist/.  Create a sibling
directory such as build_unix/ and run ../dist/configure from there.])
    ;;
esac
AC_MSG_RESULT([$abs_builddir])

# -------------------------------------------------------------------------
# Version components.  Two versions (dist/release_name.sh says why):
# the ABI level MAJOR.MINOR.PATCH from dist/version.in, which names the
# SONAME, the real-file name and the XTC_VERSION_MAJOR/_MINOR/_PATCH
# macros, and the release name (dist/release.in, defaulting to the ABI
# level), which is XTC_VERSION_STRING and pkg-config's Version.
# -------------------------------------------------------------------------
xtc_version_full=`cat "$srcdir/version.in"`
xtc_version_major=`echo "$xtc_version_full" | sed -e 's/^\([[0-9]]*\).*/\1/'`
xtc_version_minor=`echo "$xtc_version_full" | sed -e 's/^[[0-9]]*\.\([[0-9]]*\).*/\1/'`
xtc_version_patch=`echo "$xtc_version_full" | sed -e 's/^[[0-9]]*\.[[0-9]]*\.\([[0-9]]*\).*/\1/'`
xtc_release_name=`sh "$srcdir/release_name.sh" "$srcdir"` ||
	AC_MSG_ERROR([dist/release.in is not a valid release name])
AC_SUBST([XTC_VERSION_FULL],  [$xtc_version_full])
AC_SUBST([XTC_VERSION_MAJOR], [$xtc_version_major])
AC_SUBST([XTC_VERSION_MINOR], [$xtc_version_minor])
AC_SUBST([XTC_VERSION_PATCH], [$xtc_version_patch])
AC_SUBST([XTC_RELEASE_NAME],  [$xtc_release_name])

AC_DEFINE_UNQUOTED([XTC_VERSION_STRING],
	["$xtc_release_name"], [Release name: the ABI level or a CalVer date])
AC_DEFINE_UNQUOTED([XTC_VERSION_MAJOR],
	[$xtc_version_major], [ABI level, major])
AC_DEFINE_UNQUOTED([XTC_VERSION_MINOR],
	[$xtc_version_minor], [ABI level, minor])
AC_DEFINE_UNQUOTED([XTC_VERSION_PATCH],
	[$xtc_version_patch], [ABI level, patch])

# -------------------------------------------------------------------------
# Toolchain.
# -------------------------------------------------------------------------

# A ThreadSanitizer build whose runtime cannot link or run fails inside
# AC_PROG_CC with "cannot run C compiled programs", which names neither
# cause.  Two are common, so test for them first and say which:
#   - the compiler's TSan runtime is not installed (Fedora ships gcc's as
#     the separate libtsan package; the link fails on libtsan.so);
#   - gcc's libtsan aborts at start with "unexpected memory mapping" on a
#     kernel with more mmap randomization than it supports
#     (vm.mmap_rnd_bits).  It fails at random, so try a few runs.
# A cross build cannot run the program, so it only links.
case " $CFLAGS $LDFLAGS " in
  *-fsanitize=thread*|*-fsanitize=*,thread*)
    AC_MSG_CHECKING([whether the ThreadSanitizer runtime links and runs])
    xtc_tsan_cc=${CC:-cc}
    printf 'int main(void) { return 0; }\n' > conftest_tsan.c
    AS_IF([$xtc_tsan_cc $CFLAGS $LDFLAGS -o conftest_tsan conftest_tsan.c \
            > conftest_tsan.err 2>&1],
      [:],
      [AC_MSG_RESULT([no])
       xtc_tsan_why=`grep tsan conftest_tsan.err | head -n 1`
       AS_IF([test -n "$xtc_tsan_why"],
         [AC_MSG_ERROR([$xtc_tsan_cc cannot link -fsanitize=thread because its ThreadSanitizer runtime (libtsan) is not installed: $xtc_tsan_why.  Install it (Fedora: dnf install libtsan) or use clang.])],
         [xtc_tsan_why=`head -n 1 conftest_tsan.err`
          AC_MSG_ERROR([$xtc_tsan_cc cannot link -fsanitize=thread: $xtc_tsan_why])])])
    AS_IF([test "x$host_alias" = x || test "x$host_alias" = "x$build_alias"],
      [for xtc_tsan_i in 1 2 3 4 5 6 7 8; do
         (./conftest_tsan) > conftest_tsan.err 2>&1 && continue
         AC_MSG_RESULT([no])
         AS_IF([grep -q 'unexpected memory mapping' conftest_tsan.err ||
                (setarch `uname -m` -R ./conftest_tsan) > /dev/null 2>&1],
           [AC_MSG_ERROR([the ThreadSanitizer runtime of $xtc_tsan_cc fails at start ("unexpected memory mapping", or a crash that address randomization off avoids): it does not support this kernel's mmap randomization (vm.mmap_rnd_bits).  Run configure and the tests under "setarch `uname -m` -R", lower vm.mmap_rnd_bits, or use clang.])],
           [xtc_tsan_why=`head -n 1 conftest_tsan.err`
            AC_MSG_ERROR([a -fsanitize=thread program built by $xtc_tsan_cc fails to run: $xtc_tsan_why])])
       done])
    rm -f conftest_tsan conftest_tsan.c conftest_tsan.err
    AC_MSG_RESULT([yes])
    ;;
esac

AC_PROG_CC
# A 64-bit off_t on a 32-bit host, where the libc's default can be 32 bits
# (src/inc/fs_int.h asserts the size).  It lands in xtc_config.h, so a
# library source must include xtc_int.h before any system header.
AC_SYS_LARGEFILE
AC_PROG_INSTALL
AC_PROG_RANLIB
AC_PROG_AWK

# -------------------------------------------------------------------------
# Optional shared library.  Default off so the historical static-only
# build keeps working unchanged; --enable-shared additionally builds and
# installs libxtc.so with the dist/libxtc.map version script.
# -------------------------------------------------------------------------
AC_ARG_ENABLE([shared],
  [AS_HELP_STRING([--enable-shared],
    [Also build and install a shared libxtc.so (default: no).])],
  [xtc_enable_shared=$enableval], [xtc_enable_shared=no])
AC_MSG_CHECKING([whether to build a shared library])
AC_MSG_RESULT([$xtc_enable_shared])
AC_SUBST([XTC_ENABLE_SHARED], [$xtc_enable_shared])

# -------------------------------------------------------------------------
# The examples live in their own repository (libxtc-examples), carried as
# the git submodule `examples/`.  A checkout without it (a shallow clone,
# `git clone` without --recurse-submodules, a tarball without it) still
# builds and checks the library; `make check` then SKIPs the tests that
# compile example sources, and says so.  `git submodule update --init
# --recursive` brings them back.
# -------------------------------------------------------------------------
AC_MSG_CHECKING([for the examples submodule])
AS_IF([test -f "$srcdir/../examples/README.md"],
  [xtc_have_examples=yes], [xtc_have_examples=no])
AC_MSG_RESULT([$xtc_have_examples])
AS_IF([test "x$xtc_have_examples" = xyes],
  [XTC_EXAMPLE_TESTS_C='test_pgmock_smoke'
   XTC_EXAMPLE_TESTS_PBT='pbt_qsel'
   XTC_CHECK_EXAMPLES='check-examples'],
  [XTC_EXAMPLE_TESTS_C=''
   XTC_EXAMPLE_TESTS_PBT=''
   XTC_CHECK_EXAMPLES='check-examples-skip'
   AC_MSG_WARN([examples/ is empty: run `git submodule update --init --recursive` to test the examples])])
AC_SUBST([XTC_HAVE_EXAMPLES], [$xtc_have_examples])
AC_SUBST([XTC_EXAMPLE_TESTS_C])
AC_SUBST([XTC_EXAMPLE_TESTS_PBT])
AC_SUBST([XTC_CHECK_EXAMPLES])

AC_ARG_ENABLE([sched-policy],
  [AS_HELP_STRING([--enable-sched-policy],
    [Enable optional runtime lane policies (default: no).])],
  [xtc_enable_sched_policy=$enableval], [xtc_enable_sched_policy=no])
AS_CASE([$xtc_enable_sched_policy],
  [yes], [AC_DEFINE([XTC_ENABLE_SCHED_POLICY], 1,
    [Define to enable optional runtime lane policies.])],
  [no], [], [AC_MSG_ERROR([--enable-sched-policy accepts only yes or no])])

# Diagnostic build: enables runtime invariant checks that abort on
# violation (e.g. unaligned direct I/O).  Off by default; for
# development and CI hardening, not production.
AC_ARG_ENABLE([diagnostic],
  [AS_HELP_STRING([--enable-diagnostic],
    [Enable runtime DIAGNOSTIC assertions (aborts on violations; default: no).])],
  [xtc_enable_diagnostic=$enableval], [xtc_enable_diagnostic=no])
AC_MSG_CHECKING([whether to enable diagnostic assertions])
AC_MSG_RESULT([$xtc_enable_diagnostic])
AS_IF([test "x$xtc_enable_diagnostic" = xyes],
  [AC_DEFINE([XTC_DIAGNOSTIC], 1,
    [Define to enable runtime diagnostic assertions.])])

# Strict calling context: log one line for each call made where its
# @context tag does not allow it (docs/upgrading-3.0.md).  On in a
# diagnostic build whatever this says (src/inc/xtc_int.h).
AC_ARG_ENABLE([strict-context],
  [AS_HELP_STRING([--enable-strict-context],
    [Log each call made outside its @context tag, once per call site, through the default logger (default: no; on with --enable-diagnostic).])],
  [xtc_enable_strict_context=$enableval], [xtc_enable_strict_context=no])
AC_MSG_CHECKING([whether to report off-context calls])
AS_IF([test "x$xtc_enable_diagnostic" = xyes],
  [xtc_enable_strict_context=yes])
AC_MSG_RESULT([$xtc_enable_strict_context])
AS_IF([test "x$xtc_enable_strict_context" = xyes],
  [AC_DEFINE([XTC_STRICT_CONTEXT], 1,
    [Define to log calls made outside their @context tag.])])

# pthread
AC_SEARCH_LIBS([pthread_create], [pthread], [],
  [AC_MSG_ERROR([xtc requires pthreads])])
# librt for clock_gettime on older glibcs (no-op on modern ones).
AC_SEARCH_LIBS([clock_gettime], [rt], [], [])
# timer_create / timer_settime / timer_delete (the per-thread preemption
# timer in preempt.c) live in librt on FreeBSD and older glibc, in libc
# on modern glibc.  Find them wherever they are so the link does not
# hardcode -lrt (and does not need it where they are in libc).
AC_SEARCH_LIBS([timer_create], [rt], [], [])
# shm_open lives in librt on older glibc, libc on modern glibc / *BSD,
# and libc on macOS (no librt at all).  Find it wherever it is so the
# shm test does not hardcode -lrt.
AC_SEARCH_LIBS([shm_open], [rt], [], [])

# -------------------------------------------------------------------------
# L1 I/O backend selection.
# -------------------------------------------------------------------------
AC_ARG_WITH([io-backend],
  [AS_HELP_STRING([--with-io-backend=auto|poll|epoll|uring|kqueue|iocp|solaris|aix|sim],
    [Pick the L1 I/O backend (default: auto).])],
  [xtc_io_backend=$withval], [xtc_io_backend=auto])

AC_ARG_WITH([liburing],
  [AS_HELP_STRING([--with-liburing=PATH],
    [Path to a liburing install (overrides pkg-config search).])],
  [xtc_with_liburing=$withval], [xtc_with_liburing=auto])

# DPDK: OPTIONAL userspace-networking dependency.  Default OFF -- DPDK
# is a heavyweight L2 poll-mode-driver stack (EAL, hugepages) only worth
# pulling in for a dedicated userspace-networking deployment.  This
# probe just DETECTS libdpdk via pkg-config and defines XTC_HAVE_DPDK so
# a future DPDK I/O backend can be wired; the
# default build neither needs nor links it.  --with-dpdk=yes requires it.
AC_ARG_WITH([dpdk],
  [AS_HELP_STRING([--with-dpdk=auto|yes|no|PATH],
    [Detect DPDK for the optional userspace-networking backend (default: no).])],
  [xtc_with_dpdk=$withval], [xtc_with_dpdk=no])
have_dpdk=no
dpdk_cflags=
dpdk_libs=
AS_IF([test "x$xtc_with_dpdk" != xno],
  [AC_PATH_PROG([PKG_CONFIG], [pkg-config], [no])
   AS_IF([test "x$xtc_with_dpdk" = xauto || test "x$xtc_with_dpdk" = xyes],
     [AS_IF([test "x$PKG_CONFIG" != xno && $PKG_CONFIG --exists libdpdk 2>/dev/null],
        [have_dpdk=yes
         dpdk_cflags=`$PKG_CONFIG --cflags libdpdk`
         dpdk_libs=`$PKG_CONFIG --libs libdpdk`],
        [AS_IF([test "x$xtc_with_dpdk" = xyes],
          [AC_MSG_ERROR([--with-dpdk=yes: libdpdk not found via pkg-config])])])],
     [# Explicit PATH to a DPDK prefix.
      AS_IF([test -f "$xtc_with_dpdk/lib/pkgconfig/libdpdk.pc"],
        [PKG_CONFIG_PATH="$xtc_with_dpdk/lib/pkgconfig:$PKG_CONFIG_PATH"
         export PKG_CONFIG_PATH
         have_dpdk=yes
         dpdk_cflags=`pkg-config --cflags libdpdk 2>/dev/null`
         dpdk_libs=`pkg-config --libs libdpdk 2>/dev/null`],
        [AC_MSG_ERROR([--with-dpdk=$xtc_with_dpdk: libdpdk.pc not found])])])])
AS_IF([test "x$have_dpdk" = xyes],
  [AC_DEFINE([XTC_HAVE_DPDK], 1,
     [Define to 1 if DPDK (libdpdk) is available for the optional
      userspace-networking backend])])
AC_SUBST([XTC_DPDK_CFLAGS], [$dpdk_cflags])
AC_SUBST([XTC_DPDK_LIBS],   [$dpdk_libs])

# ------------------------------------------------------------------
# Attached-compute (GPU / NPU) support -- the xtc_accel fiber-parking
# bridge over accelerator completion fences (src/ptc/accel.c).
#
# This needs NO vendor SDK and NO device library to build: the device
# probe scans /dev/dri (+ /dev/accel on Linux) with opendir, and the
# fence wait parks a fiber on a pollable fence fd through the existing
# loop-readiness path.  So what gates it is whether the platform's
# fence fds are pollable through that path:
#   - Linux: the DRM/accel subsystem (a dma-fence sync_file is
#     epoll/io_uring pollable); keyed off the DRM uapi header.
#   - FreeBSD (drm-kmod): a sync_file is a LinuxKPI file whose
#     kqfilter reports EVFILT_READ when the fence signals; eventfd(2)
#     is kqueue pollable.  No header needed.
#   - illumos: eventfd and pipe fences are event-port pollable; DRM
#     sync_files of the solnix ports are NOT (they poll ready at once),
#     and the wait refuses them at run time (docs/KNOWN_ISSUES.md).
# Auto-detected, default on there, forceable off with --without-accel.
#
# If libdrm is additionally available (pkg-config) we record it
# (XTC_HAVE_LIBDRM) so a future richer fence path can use it -- but the
# base poll path deliberately does not require it, so a missing libdrm
# never disables accel support.
AC_ARG_WITH([accel],
  [AS_HELP_STRING([--with-accel=auto|yes|no],
    [Attached-compute (GPU/NPU) fence-wait + device probe support
     (default: auto -- on for Linux with the DRM uapi header, FreeBSD,
     and illumos).])],
  [xtc_with_accel=$withval], [xtc_with_accel=auto])
have_accel=no
have_libdrm=no
accel_cflags=
accel_libs=
AS_IF([test "x$xtc_with_accel" != xno],
  [AS_CASE([$host_os],
     [freebsd*|solaris*|illumos*], [have_accel=yes],
     [AC_CHECK_HEADER([linux/dma-buf.h],
        [have_accel=yes],
        [AC_CHECK_HEADER([drm/drm.h], [have_accel=yes],
           [AC_CHECK_HEADER([libdrm/drm.h], [have_accel=yes],
              [have_accel=no])])])])
   AS_IF([test "x$xtc_with_accel" = xyes && test "x$have_accel" = xno],
     [AC_MSG_ERROR([--with-accel=yes: no pollable accelerator fence support on $host_os (Linux needs the DRM uapi header; FreeBSD and illumos need nothing)])])
   # Optional libdrm enhancement (never required for the fence path).
   AS_IF([test "x$have_accel" = xyes],
     [AC_PATH_PROG([PKG_CONFIG], [pkg-config], [no])
      AS_IF([test "x$PKG_CONFIG" != xno && $PKG_CONFIG --exists libdrm 2>/dev/null],
        [have_libdrm=yes
         accel_cflags=`$PKG_CONFIG --cflags libdrm`
         accel_libs=`$PKG_CONFIG --libs libdrm`])])])
AC_MSG_CHECKING([for attached-compute (accel) fence support])
AC_MSG_RESULT([$have_accel])
AS_IF([test "x$have_accel" = xyes],
  [AC_DEFINE([XTC_HAVE_ACCEL], 1,
     [Define to 1 if accelerator fence fds are pollable on this platform
      (Linux DRM/accel, FreeBSD drm-kmod, illumos) for the attached-compute
      (GPU/NPU) fence-wait + device probe support])])
AS_IF([test "x$have_libdrm" = xyes],
  [AC_DEFINE([XTC_HAVE_LIBDRM], 1,
     [Define to 1 if libdrm is available (optional enhancement for the
      accel fence path; the base sync_file poll path does not need it)])])
AC_SUBST([XTC_ACCEL_CFLAGS], [$accel_cflags])
AC_SUBST([XTC_ACCEL_LIBS],   [$accel_libs])
AC_SUBST([XTC_HAVE_ACCEL],   [$have_accel])

have_epoll=no
have_kqueue=no
have_uring=no
uring_cflags=
uring_libs=
AC_CHECK_HEADER([sys/epoll.h], [have_epoll=yes], [have_epoll=no])
AC_CHECK_HEADER([sys/event.h], [have_kqueue=yes], [have_kqueue=no])

# execinfo (backtrace/backtrace_symbols_fd) for native stack dumps in
# the panic/abort facility.  This tier is taken only where both
# functions link with the libraries this configure uses and where
# backtrace_symbols_fd is safe in a signal handler: glibc, macOS, and
# illumos, whose versions format each line into a buffer on the stack.
# The libexecinfo of FreeBSD, NetBSD, OpenBSD, and DragonFly builds the
# lines with calloc and realloc, and a crash handler that allocates
# hangs when the fault is inside the allocator, so those hosts take the
# builtin unwinder below, as musl does for want of the header.
#
# Both functions are checked because one says nothing about the other:
# a sanitizer runtime exports a backtrace of its own, which this check
# finds on a host whose libc has neither.
xtc_have_execinfo=no
AS_CASE([$host_os],
  [freebsd*|netbsd*|openbsd*|dragonfly*], [],
  [AC_CHECK_HEADER([execinfo.h],
    [AC_CHECK_FUNC([backtrace],
      [AC_CHECK_FUNC([backtrace_symbols_fd],
        [AC_DEFINE([XTC_HAVE_EXECINFO], 1,
           [Define to 1 if <execinfo.h> backtrace() and
            backtrace_symbols_fd() link and are safe in a signal handler])
         xtc_have_execinfo=yes])])])])

# mkostemp(template, O_CLOEXEC): mkstemp with open(2) flags, so a
# temporary file is close-on-exec from the moment it exists.  glibc, musl,
# FreeBSD and illumos declare it under the feature macros xtc_int.h sets
# (behind __BSD_VISIBLE on the BSDs and __EXTENSIONS__ on illumos, both of
# which xtc_int.h defines); macOS's SDK declares it under none.  It is not
# in POSIX, so probe rather than assume; without it xtc_fs_mkstemp opens a
# name of its own O_CREAT | O_EXCL | O_CLOEXEC instead (os_file.c).
#
# NB: the test takes the function's ADDRESS.  A plain call would only
# WARN about a missing declaration under clang and under gcc before 14,
# so the link would succeed against the libc symbol and the probe would
# answer yes on a platform where os_file.c cannot see the prototype.
AC_MSG_CHECKING([for mkostemp under the libxtc feature macros])
AC_LINK_IFELSE([AC_LANG_PROGRAM(
  [[#ifndef _XOPEN_SOURCE
    # define _XOPEN_SOURCE 700
    #endif
    #ifndef _DEFAULT_SOURCE
    # define _DEFAULT_SOURCE 1
    #endif
    #if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
    # define _DARWIN_C_SOURCE 1
    #endif
    #if defined(__FreeBSD__) || defined(__DragonFly__) || \
        defined(__NetBSD__) || defined(__OpenBSD__)
    # ifndef __BSD_VISIBLE
    #  define __BSD_VISIBLE 1
    # endif
    #endif
    #if (defined(__sun) || defined(__illumos__)) && !defined(__EXTENSIONS__)
    # define __EXTENSIONS__ 1
    #endif
    #if defined(__linux__) && !defined(_GNU_SOURCE)
    # define _GNU_SOURCE
    #endif
    #include <stdlib.h>
    #include <fcntl.h>]],
  [[char t[] = "/tmp/xtcXXXXXX";
    int (*fp)(char *, int) = mkostemp;
    return fp(t, O_CLOEXEC) < 0;]])],
  [AC_DEFINE([XTC_HAVE_MKOSTEMP], 1,
     [Define to 1 if mkostemp() is declared under the libxtc feature macros])
   AC_MSG_RESULT([yes])],
  [AC_MSG_RESULT([no])])

# Valgrind client requests: register each fiber stack with memcheck so a
# stack switch is not reported as thousands of invalid accesses.
# valgrind.h is header-only; outside valgrind a request is a few
# instructions that do nothing, once per fiber spawn and exit.
AC_CHECK_HEADER([valgrind/valgrind.h],
  [AC_DEFINE([XTC_HAVE_VALGRIND_H], 1,
     [Define to 1 if <valgrind/valgrind.h> is available])])

# Builtin unwinder (_Unwind_Backtrace from <unwind.h>).  This is the
# C++ EH-personality ABI walker provided by libgcc_s / LLVM's unwinder
# and AUTO-LINKED -- no extra -l flag.  It is the same unwinder glibc's
# backtrace() uses internally, but needs no <execinfo.h>, so it covers
# musl (and any execinfo-less target) WITHOUT a third-party libunwind
# dependency.  Probed with a compile+link test; sits ABOVE libunwind in
# priority so libunwind is demoted to an explicit opt-in.
AC_MSG_CHECKING([for _Unwind_Backtrace])
xtc_have_builtin_unwind=no
AC_LINK_IFELSE(
  [AC_LANG_PROGRAM([[#include <unwind.h>
     static _Unwind_Reason_Code cb(struct _Unwind_Context *c, void *a)
     { (void)a; (void)_Unwind_GetIP(c); return _URC_NO_REASON; }]],
    [[(void)_Unwind_Backtrace(cb, 0);]])],
  [xtc_have_builtin_unwind=yes])
AC_MSG_RESULT([$xtc_have_builtin_unwind])
# Note: a third-party libunwind installed at configure time can ship a
# <unwind.h> that omits _Unwind_Backtrace, making this probe report no
# even where the compiler's own <unwind.h> would work.  That is benign:
# on such a system libunwind is present and simply becomes the active
# backend instead.  The case this tier exists for -- a stock musl build
# with NO libunwind -- finds the compiler's <unwind.h> and reports yes.

# libunwind backtrace backend.  OPTIONAL and now DEMOTED to a fallback
# below the builtin _Unwind_Backtrace tier: it is used only when an
# execinfo-less target ALSO lacks a working _Unwind_Backtrace, or when
# the user explicitly asks for it with --with-libunwind=yes.  We still
# probe via pkg-config first (Nix-style split outputs) then a plain link
# test.  dladdr() (libdl / libc) symbolizes the addresses best-effort;
# without it the libunwind path emits raw frame addresses only.
AC_ARG_WITH([libunwind],
  [AS_HELP_STRING([--with-libunwind=auto|yes|no|PATH],
    [Use the third-party libunwind for stack backtraces.  Default auto:
     libunwind is used only when both execinfo and the builtin
     _Unwind_Backtrace are unavailable.  yes forces it above the
     builtin tier (but still below execinfo).])],
  [xtc_with_libunwind=$withval], [xtc_with_libunwind=auto])

have_libunwind=no
libunwind_cflags=
libunwind_libs=
# Under auto, do not even probe libunwind when a higher-priority backend
# (execinfo or the builtin unwinder) is present -- it would never be the
# active backend.  An explicit --with-libunwind=yes|PATH always probes.
xtc_probe_libunwind=no
AS_IF([test "x$xtc_with_libunwind" = xyes],
  [xtc_probe_libunwind=yes],
  [AS_IF([test "x$xtc_with_libunwind" != xno && test "x$xtc_with_libunwind" != xauto],
     [xtc_probe_libunwind=yes],
     [AS_IF([test "x$xtc_with_libunwind" = xauto && test "x$xtc_have_execinfo" != xyes && test "x$xtc_have_builtin_unwind" != xyes],
        [xtc_probe_libunwind=yes])])])
AS_IF([test "x$xtc_probe_libunwind" = xyes],
  [AS_IF([test "x$xtc_with_libunwind" = xauto || test "x$xtc_with_libunwind" = xyes],
     [AC_PATH_PROG([PKG_CONFIG], [pkg-config], [no])
      AS_IF([test "x$PKG_CONFIG" != xno && $PKG_CONFIG --exists libunwind 2>/dev/null],
        [have_libunwind=yes
         libunwind_cflags=`$PKG_CONFIG --cflags libunwind`
         libunwind_libs=`$PKG_CONFIG --libs libunwind`],
        [ac_save_LIBS=$LIBS
         AC_CHECK_HEADER([libunwind.h],
           [AC_CHECK_LIB([unwind], [unw_backtrace],
              [have_libunwind=yes
               libunwind_libs="-lunwind"], [have_libunwind=no])])
         LIBS=$ac_save_LIBS])],
     [# Explicit PATH to a libunwind prefix.
      AS_IF([test -f "$xtc_with_libunwind/lib/pkgconfig/libunwind.pc"],
        [PKG_CONFIG_PATH="$xtc_with_libunwind/lib/pkgconfig:$PKG_CONFIG_PATH"
         export PKG_CONFIG_PATH
         have_libunwind=yes
         libunwind_cflags=`pkg-config --cflags libunwind 2>/dev/null`
         libunwind_libs=`pkg-config --libs libunwind 2>/dev/null`],
        [AS_IF([test -f "$xtc_with_libunwind/include/libunwind.h"],
          [have_libunwind=yes
           libunwind_cflags="-I$xtc_with_libunwind/include"
           libunwind_libs="-L$xtc_with_libunwind/lib -Wl,-rpath,$xtc_with_libunwind/lib -lunwind"],
          [AC_MSG_ERROR([--with-libunwind=$xtc_with_libunwind: libunwind.h not found])])])])])

# Backend selection.  Priority:
#   1. execinfo (when present, always wins -- symbolized, signal-safe).
#   2. libunwind ONLY when forced with --with-libunwind=yes (a user who
#      explicitly wants the richer third-party unwinder over the builtin
#      one), and execinfo is absent.
#   3. builtin _Unwind_Backtrace (the no-dependency musl fallback).
#   4. libunwind as the last resort (auto found it and nothing above is
#      available).
# This demotes libunwind to opt-in: a stock musl build now uses the
# builtin unwinder and needs no -lunwind.
xtc_use_libunwind=no
xtc_use_builtin_unwind=no
AS_IF([test "x$xtc_have_execinfo" = xyes],
  [: # execinfo is the active backend; nothing else to enable.
   libunwind_cflags=
   libunwind_libs=],
  [AS_IF([test "x$xtc_with_libunwind" = xyes && test "x$have_libunwind" = xyes],
     [xtc_use_libunwind=yes],
     [AS_IF([test "x$xtc_have_builtin_unwind" = xyes],
        [xtc_use_builtin_unwind=yes
         libunwind_cflags=
         libunwind_libs=],
        [AS_IF([test "x$have_libunwind" = xyes],
           [xtc_use_libunwind=yes],
           [libunwind_cflags=
            libunwind_libs=])])])])

# An explicit --with-libunwind=yes that could not be honoured is worth
# saying out loud.  The build still succeeds on a documented tier
# (execinfo wins over libunwind by design; the builtin unwinder is the
# no-dependency fallback), so this is a warning and not an error -- but
# without it a caller who asked for libunwind and got another tier has
# to read xtc_config.h to find out.  The --with-libunwind=PATH form
# stays an error above, because there the caller named a prefix that
# must exist.
AS_IF([test "x$xtc_with_libunwind" = xyes && test "x$xtc_use_libunwind" != xyes],
  [AS_IF([test "x$have_libunwind" = xyes],
     [AC_MSG_WARN([--with-libunwind=yes: execinfo takes priority; using the execinfo backtrace tier])],
     [AC_MSG_WARN([--with-libunwind=yes: no usable libunwind found; using another backtrace tier (see XTC_HAVE_* in xtc_config.h)])])])

AS_IF([test "x$xtc_use_libunwind" = xyes],
  [AC_DEFINE([XTC_HAVE_LIBUNWIND], 1,
     [Define to 1 to use the libunwind stack-backtrace backend])])
AS_IF([test "x$xtc_use_builtin_unwind" = xyes],
  [AC_DEFINE([XTC_HAVE_BUILTIN_UNWIND], 1,
     [Define to 1 to use the builtin _Unwind_Backtrace backend])])

# dladdr() for best-effort symbolization on the unwind paths (libunwind
# OR builtin).  It is in libc on glibc/musl and in libdl on some
# systems; only matters when an unwind backend is the active one.
AS_IF([test "x$xtc_use_libunwind" = xyes || test "x$xtc_use_builtin_unwind" = xyes],
  [AC_SEARCH_LIBS([dladdr], [dl],
     [AC_DEFINE([XTC_HAVE_DLADDR], 1,
        [Define to 1 if dladdr() is available for symbolization])], [])])

AC_SUBST([XTC_LIBUNWIND_CFLAGS], [$libunwind_cflags])
AC_SUBST([XTC_LIBUNWIND_LIBS],   [$libunwind_libs])

# musl libc deliberately omits the ucontext.h API (swapcontext et al.)
# which the default coroutine substrate uses.  Detect this so the
# build can fail loudly with a useful message rather than blowing
# up at link time.
AC_CHECK_FUNC([swapcontext],
  [AC_DEFINE([XTC_HAVE_UCONTEXT], 1,
     [Define to 1 if swapcontext / getcontext / makecontext are available])
   xtc_have_ucontext=yes],
  [xtc_have_ucontext=no])

# Coroutine substrate.  auto (default): the hand-written fcontext on
# Linux x86-64 and aarch64 (glibc) and on macOS (ucontext's swapcontext makes a
# rt_sigprocmask system call per fiber switch, and on Linux that call
# takes one process-wide kernel lock, so multi-loop switching serializes
# on it; on macOS it sets every thread's signal mask), and wherever the
# libc has no ucontext (musl); ucontext
# elsewhere.  fctx / ucontext force one (same as -DXTC_CORO_FORCE_FCTX /
# -DXTC_CORO_FORCE_UCONTEXT).  See src/inc/coro_select.h.
AC_ARG_WITH([coro],
  [AS_HELP_STRING([--with-coro=auto|fctx|ucontext],
    [Coroutine substrate (default: auto).])],
  [xtc_coro=$withval], [xtc_coro=auto])
AS_CASE([$xtc_coro],
  [auto], [],
  [fctx], [AC_DEFINE([XTC_CORO_FORCE_FCTX], 1,
     [Define to 1 to force the fcontext coroutine substrate])],
  [ucontext],
    [AS_IF([test "x$xtc_have_ucontext" != xyes],
       [AC_MSG_ERROR([--with-coro=ucontext: this libc has no swapcontext])])
     AC_DEFINE([XTC_CORO_FORCE_UCONTEXT], 1,
       [Define to 1 to force the ucontext coroutine substrate])],
  [AC_MSG_ERROR([--with-coro must be auto, fctx or ucontext (got $xtc_coro)])])
AS_IF([test "x$xtc_with_liburing" != xno],
  [AS_IF([test "x$xtc_with_liburing" = xauto],
     [# Try pkg-config first; it knows about Nix-style split outputs.
      AC_PATH_PROG([PKG_CONFIG], [pkg-config], [no])
      AS_IF([test "x$PKG_CONFIG" != xno && $PKG_CONFIG --exists liburing 2>/dev/null],
        [have_uring=yes
         uring_cflags=`$PKG_CONFIG --cflags liburing`
         uring_libs=`$PKG_CONFIG --libs liburing`],
        [AC_CHECK_HEADER([liburing.h],
           [AC_CHECK_LIB([uring], [io_uring_queue_init],
              [have_uring=yes
               uring_libs="-luring"], [have_uring=no])])])],
     [AS_IF([test -f "$xtc_with_liburing/lib/pkgconfig/liburing.pc"],
        [have_uring=yes
         PKG_CONFIG_PATH="$xtc_with_liburing/lib/pkgconfig:$PKG_CONFIG_PATH"
         export PKG_CONFIG_PATH
         uring_cflags=`pkg-config --cflags liburing 2>/dev/null`
         uring_libs=`pkg-config --libs liburing 2>/dev/null`
         uring_libdir=`pkg-config --variable=libdir liburing 2>/dev/null`
         test -n "$uring_libdir" && uring_libs="$uring_libs -Wl,-rpath,$uring_libdir"],
        [AS_IF([test -f "$xtc_with_liburing/include/liburing.h"],
          [have_uring=yes
           uring_cflags="-I$xtc_with_liburing/include"
           uring_libs="-L$xtc_with_liburing/lib -Wl,-rpath,$xtc_with_liburing/lib -luring"],
          [AC_MSG_ERROR([--with-liburing=$xtc_with_liburing: liburing.h not found])])])])])

AC_MSG_CHECKING([for L1 I/O backend])
case "$xtc_io_backend" in
  auto)
    case "$host_os" in
      *mingw*|*cygwin*|*msys*) xtc_io_backend=iocp ;;
      *solaris*|*illumos*)     xtc_io_backend=solaris ;;
      *aix*)                   xtc_io_backend=aix ;;
      *)
        if test "$have_uring" = yes; then xtc_io_backend=uring
        elif test "$have_epoll" = yes; then xtc_io_backend=epoll
        elif test "$have_kqueue" = yes; then xtc_io_backend=kqueue
        else xtc_io_backend=poll
        fi
        ;;
    esac ;;
  uring)
    if test "$have_uring" != yes; then
      AC_MSG_ERROR([--with-io-backend=uring requires liburing (try --with-liburing=PATH)])
    fi ;;
  epoll)
    if test "$have_epoll" != yes; then
      AC_MSG_ERROR([--with-io-backend=epoll requires <sys/epoll.h>])
    fi ;;
  kqueue)
    if test "$have_kqueue" != yes; then
      AC_MSG_ERROR([--with-io-backend=kqueue requires <sys/event.h>])
    fi ;;
  poll|iocp|solaris|aix|select) ;;
  sim) ;;   # deterministic-simulation backend (DST); test-only, no platform deps
  *) AC_MSG_ERROR([invalid --with-io-backend=$xtc_io_backend]) ;;
esac
AC_MSG_RESULT([$xtc_io_backend])
AC_SUBST([XTC_IO_BACKEND], [$xtc_io_backend])
# A sim build is the deterministic-simulation library a DST test links:
# `make install` names it libxtc-sim.a with xtc-sim.pc, next to (not in
# place of) a native libxtc.a in the same prefix.  It is static only.
xtc_install_name=xtc
AS_IF([test "x$xtc_io_backend" = xsim],
  [xtc_install_name=xtc-sim
   AS_IF([test "x$xtc_enable_shared" = xyes],
     [AC_MSG_ERROR([--with-io-backend=sim builds the static test library libxtc-sim.a only; drop --enable-shared])])])
AC_SUBST([XTC_INSTALL_NAME], [$xtc_install_name])
AC_SUBST([XTC_URING_CFLAGS], [$uring_cflags])
AC_SUBST([XTC_URING_LIBS],   [$uring_libs])

# Windows: the IOCP backend needs ws2_32 (Winsock).  We add it to LIBS
# unconditionally on mingw/cygwin since other backends won't be picked
# anyway.
xtc_extra_libs=
case "$host_os" in
  *mingw*|*cygwin*|*msys*)
    # ws2_32 for sockets, ntdll for the AFD poll fast path
    # (NtCreateFile / NtDeviceIoControlFile / NtCancelIoFileEx) in the
    # IOCP backend, and dbghelp for the DbgHelp backtrace backend
    # (CaptureStackBackTrace + SymFromAddr).
    # synchronization for WaitOnAddress (src/os/os_futex.c), and
    # advapi32 for the security descriptor xtc_fs_mkdir_mode builds
    # (ConvertStringSecurityDescriptorToSecurityDescriptorW).
    xtc_extra_libs="-lws2_32 -lntdll -ldbghelp -lsynchronization -ladvapi32"
    ;;
  *solaris*|*illumos*)
    # kstat and lgrp for xtc_topology (src/os/os_topo.c).
    xtc_extra_libs="-lsocket -lnsl -lkstat -llgrp"
    ;;
esac
AC_SUBST([XTC_PLATFORM_LIBS], [$xtc_extra_libs])

# Shared-library link style.  Darwin's ld64 rejects the ELF/SysV flags
# (-shared, -soname, --version-script) and names shared objects
# libNAME.VERSION.dylib, so it needs -dynamiclib, -install_name,
# versioned .dylib names, and an -exported_symbols_list in place of the
# ELF version script.  Decide this at CONFIGURE time and AC_SUBST the
# pieces, so dist/Makefile.in stays free of GNU-make-only constructs
# (no $(shell)/ifeq) -- the Makefile must parse under BSD make too (the
# distclean gate's inner build invokes bare `make`, which is BSD make
# on FreeBSD).
case "$host_os" in
  *darwin*)
    xtc_shlib_linkname='libxtc.dylib'
    xtc_shlib_soname='libxtc.$(XTC_VERSION_MAJOR).dylib'
    xtc_shlib_real='libxtc.$(XTC_VERSION_FULL).dylib'
    xtc_shlib_deps='$(LIB_OBJS) libxtc.exp'
    xtc_shlib_ldflags='-dynamiclib -fPIC -install_name $(libdir)/libxtc.$(XTC_VERSION_MAJOR).dylib -compatibility_version $(XTC_VERSION_MAJOR).0 -current_version $(XTC_VERSION_FULL) -Wl,-exported_symbols_list,libxtc.exp'
    xtc_shlib_style='darwin'
    ;;
  *solaris*|*illumos*)
    # The illumos link-editor (what gcc drives there; it ignores
    # -fuse-ld) rejects --version-script and reads a version 2 mapfile
    # instead.  The mapfile cannot hold a glob, so libxtc.mapfile is
    # generated from dist/libxtc.map and the objects' symbols at build
    # time (dist/libxtc_mapfile.awk), and the exported set and its
    # version nodes stay the ELF build's.
    xtc_shlib_linkname='libxtc.so'
    xtc_shlib_soname='libxtc.so.$(XTC_VERSION_MAJOR)'
    xtc_shlib_real='libxtc.so.$(XTC_VERSION_FULL)'
    xtc_shlib_deps='$(LIB_OBJS) libxtc.mapfile'
    xtc_shlib_ldflags='-shared -fPIC -Wl,-h,libxtc.so.$(XTC_VERSION_MAJOR) -Wl,-M,libxtc.mapfile'
    xtc_shlib_style='elf'
    ;;
  *)
    xtc_shlib_linkname='libxtc.so'
    xtc_shlib_soname='libxtc.so.$(XTC_VERSION_MAJOR)'
    xtc_shlib_real='libxtc.so.$(XTC_VERSION_FULL)'
    xtc_shlib_deps='$(LIB_OBJS) $(VERSION_SCRIPT)'
    xtc_shlib_ldflags='-shared -fPIC -Wl,-soname,libxtc.so.$(XTC_VERSION_MAJOR) -Wl,--version-script=$(VERSION_SCRIPT)'
    xtc_shlib_style='elf'
    ;;
esac
# libxtc.so registers fork handlers when it is loaded (the blocking pool,
# src/ptc/blocking.c, and xtc_rcu, src/ptc/rcu.c).  FreeBSD drops a
# library's handlers at dlclose only when libthr was loaded at startup:
# when libthr arrives with a dlopened libxtc, the handlers outlive the
# unmapped text and the next fork crashes.  -z nodelete keeps the library
# mapped, as libthr is itself.
case "$host_os" in
  *freebsd*)
    xtc_shlib_ldflags="$xtc_shlib_ldflags -Wl,-z,nodelete"
    ;;
esac
AC_SUBST([XTC_SHLIB_LINKNAME], [$xtc_shlib_linkname])
AC_SUBST([XTC_SHLIB_SONAME],   [$xtc_shlib_soname])
AC_SUBST([XTC_SHLIB_REAL],     [$xtc_shlib_real])
AC_SUBST([XTC_SHLIB_DEPS],     [$xtc_shlib_deps])
AC_SUBST([XTC_SHLIB_LDFLAGS],  [$xtc_shlib_ldflags])
AC_SUBST([XTC_SHLIB_STYLE],    [$xtc_shlib_style])

AS_CASE([$xtc_io_backend],
  [epoll],   [AC_DEFINE([XTC_IO_BACKEND_EPOLL],   1, [Linux epoll backend])],
  [poll],    [AC_DEFINE([XTC_IO_BACKEND_POLL],    1, [POSIX poll backend])],
  [uring],   [AC_DEFINE([XTC_IO_BACKEND_URING],   1, [Linux io_uring backend])],
  [kqueue],  [AC_DEFINE([XTC_IO_BACKEND_KQUEUE],  1, [BSD/macOS kqueue backend])],
  [iocp],    [AC_DEFINE([XTC_IO_BACKEND_IOCP],    1, [Windows IOCP backend (stub)])],
  [solaris], [AC_DEFINE([XTC_IO_BACKEND_SOLARIS], 1, [Solaris event ports backend (stub)])],
  [aix],     [AC_DEFINE([XTC_IO_BACKEND_AIX],     1, [AIX pollset backend (stub)])],
  [select],  [AC_DEFINE([XTC_IO_BACKEND_SELECT],  1, [POSIX select(2) backend (fallback)])],
  [sim],     [AC_DEFINE([XTC_IO_BACKEND_SIM],     1, [Deterministic-simulation backend (DST; test-only)])])

# -------------------------------------------------------------------------
# TLS backend selection.
#
# One tls_<backend>.c is compiled per build.  Each backend fronts the
# same internal seam (the public xtc_tls_* API); the rest of the library
# is backend-agnostic.  --with-tls picks the backend at configure time,
# the same discipline as --with-io-backend.  Detection prefers
# pkg-config (Nix split outputs, custom prefixes) and falls back to a
# header/lib probe.
# -------------------------------------------------------------------------
AC_ARG_WITH([tls],
  [AS_HELP_STRING([--with-tls=openssl|libressl|boringssl|mbedtls|gnutls|wolfssl|schannel|none|auto],
    [Select the TLS backend (default: auto).])],
  [xtc_tls=$withval], [xtc_tls=auto])

xtc_tls_backend=none
XTC_TLS_CFLAGS=
XTC_TLS_LIBS=

AC_PATH_PROG([PKG_CONFIG], [pkg-config], [no])

AC_MSG_CHECKING([for TLS backend])
case "$xtc_tls" in
  auto)
    # Try OpenSSL (or its API-compatible drop-in: LibreSSL).  Both
    # ship libssl.so + libcrypto.so + openssl/ssl.h, so the same
    # detection works for either.  No other backend is auto-selected:
    # they must be requested explicitly so a build stays reproducible.
    ac_save_LIBS=$LIBS
    AC_CHECK_LIB([ssl], [SSL_CTX_new],
      [ac_have_ssl_lib=yes], [ac_have_ssl_lib=no], [-lcrypto])
    LIBS=$ac_save_LIBS
    AC_CHECK_HEADER([openssl/ssl.h],
      [ac_have_ssl_hdr=yes], [ac_have_ssl_hdr=no])
    AS_IF([test "x$ac_have_ssl_lib" = xyes && test "x$ac_have_ssl_hdr" = xyes],
      [xtc_tls_backend=openssl
       XTC_TLS_LIBS="-lssl -lcrypto"],
      [xtc_tls_backend=none])
    ;;
  openssl|libressl)
    # Explicit request -- fail loudly if not present.  The two share
    # an ABI; we keep both names so users can document which they
    # actually built against.  When the header is not on the default
    # include path (Nix keeps it in a separate -dev output, a custom
    # prefix), take the flags from pkg-config's openssl module, as the
    # boringssl branch does.
    AC_CHECK_HEADER([openssl/ssl.h], [ac_have_ssl_hdr=yes],
      [ac_have_ssl_hdr=no])
    AS_IF([test "x$ac_have_ssl_hdr" = xno && test "x$PKG_CONFIG" != xno &&
           $PKG_CONFIG --exists openssl 2>/dev/null],
      [XTC_TLS_CFLAGS=`$PKG_CONFIG --cflags openssl`
       XTC_TLS_LIBS=`$PKG_CONFIG --libs openssl`
       ac_save_CPPFLAGS=$CPPFLAGS
       CPPFLAGS="$CPPFLAGS $XTC_TLS_CFLAGS"
       AS_UNSET([ac_cv_header_openssl_ssl_h])
       AC_CHECK_HEADER([openssl/ssl.h], [ac_have_ssl_hdr=yes], [])
       CPPFLAGS=$ac_save_CPPFLAGS])
    AS_IF([test "x$ac_have_ssl_hdr" = xno],
      [AC_MSG_ERROR([--with-tls=$xtc_tls: openssl/ssl.h not found (nor through pkg-config openssl)])])
    AS_IF([test -z "$XTC_TLS_LIBS"], [XTC_TLS_LIBS="-lssl -lcrypto"])
    ac_save_LIBS=$LIBS
    LIBS="$XTC_TLS_LIBS $LIBS"
    AC_MSG_CHECKING([for SSL_CTX_new with $XTC_TLS_LIBS])
    AC_LINK_IFELSE([AC_LANG_CALL([], [SSL_CTX_new])],
      [AC_MSG_RESULT([yes]); ac_have_ssl_lib=yes],
      [AC_MSG_RESULT([no]); ac_have_ssl_lib=no])
    LIBS=$ac_save_LIBS
    # The header was on the default path but the library is not (a
    # libdir only pkg-config knows): take pkg-config's libs.
    AS_IF([test "x$ac_have_ssl_lib" = xno && test "x$PKG_CONFIG" != xno &&
           $PKG_CONFIG --exists openssl 2>/dev/null],
      [XTC_TLS_LIBS=`$PKG_CONFIG --libs openssl`
       LIBS="$XTC_TLS_LIBS $LIBS"
       AC_MSG_CHECKING([for SSL_CTX_new with $XTC_TLS_LIBS])
       AC_LINK_IFELSE([AC_LANG_CALL([], [SSL_CTX_new])],
         [AC_MSG_RESULT([yes]); ac_have_ssl_lib=yes],
         [AC_MSG_RESULT([no])])
       LIBS=$ac_save_LIBS])
    AS_IF([test "x$ac_have_ssl_lib" = xno],
      [AC_MSG_ERROR([--with-tls=$xtc_tls: libssl not found (nor through pkg-config openssl)])])
    xtc_tls_backend=openssl
    AS_IF([test "x$xtc_tls" = xlibressl],
      [xtc_tls_flavor=libressl], [xtc_tls_flavor=openssl])
    ;;
  boringssl)
    # BoringSSL is OpenSSL-API compatible, so it uses the same
    # tls_openssl.c backend; tls_openssl.c gates the few API gaps
    # (it lacks SSL_read_ex/SSL_write_ex) on OPENSSL_IS_BORINGSSL,
    # which BoringSSL's openssl/base.h defines.  BoringSSL is rarely
    # installed system-wide, so the user typically points at a build
    # tree via CPPFLAGS=-I.../include and LDFLAGS=-L.../lib; we honor
    # pkg-config (some distros ship a boringssl.pc) but fall back to
    # the plain header + -lssl -lcrypto search.
    AS_IF([test "x$PKG_CONFIG" != xno && $PKG_CONFIG --exists openssl 2>/dev/null && $PKG_CONFIG --variable=enginesdir openssl 2>/dev/null | grep -qi boring],
      [XTC_TLS_CFLAGS=`$PKG_CONFIG --cflags openssl`
       XTC_TLS_LIBS=`$PKG_CONFIG --libs openssl`], [:])
    ac_save_CPPFLAGS=$CPPFLAGS
    CPPFLAGS="$CPPFLAGS $XTC_TLS_CFLAGS"
    AC_CHECK_HEADER([openssl/ssl.h], [],
      [AC_MSG_ERROR([--with-tls=boringssl: openssl/ssl.h not found; set CPPFLAGS=-I<boringssl>/include])])
    AC_MSG_CHECKING([whether openssl/ssl.h is BoringSSL])
    AC_COMPILE_IFELSE(
      [AC_LANG_PROGRAM([[#include <openssl/ssl.h>]],
         [[#ifndef OPENSSL_IS_BORINGSSL
           #error not boringssl
           #endif]])],
      [AC_MSG_RESULT([yes])],
      [AC_MSG_RESULT([no])
       AC_MSG_ERROR([--with-tls=boringssl: the openssl/ssl.h on the include path is not BoringSSL (OPENSSL_IS_BORINGSSL undefined); fix CPPFLAGS])])
    CPPFLAGS=$ac_save_CPPFLAGS
    xtc_tls_backend=openssl
    xtc_tls_flavor=boringssl
    AS_IF([test -z "$XTC_TLS_LIBS"], [XTC_TLS_LIBS="-lssl -lcrypto"])
    ;;
  mbedtls)
    # mbedTLS splits into libmbedtls (TLS) + libmbedx509 + libmbedcrypto.
    # Its mbedtls.pc emits only -lmbedtls (the shared object carries the
    # other two as NEEDED), but linking our static libxtc.a needs all
    # three named explicitly, so append the lower layers after the
    # pkg-config output.
    AS_IF([test "x$PKG_CONFIG" != xno && $PKG_CONFIG --exists mbedtls 2>/dev/null],
      [XTC_TLS_CFLAGS=`$PKG_CONFIG --cflags mbedtls`
       XTC_TLS_LIBS="`$PKG_CONFIG --libs mbedtls` -lmbedx509 -lmbedcrypto"],
      [AC_CHECK_HEADER([mbedtls/ssl.h], [],
         [AC_MSG_ERROR([--with-tls=mbedtls: mbedtls/ssl.h not found])])
       XTC_TLS_LIBS="-lmbedtls -lmbedx509 -lmbedcrypto"])
    xtc_tls_backend=mbedtls
    ;;
  gnutls)
    AS_IF([test "x$PKG_CONFIG" != xno && $PKG_CONFIG --exists gnutls 2>/dev/null],
      [XTC_TLS_CFLAGS=`$PKG_CONFIG --cflags gnutls`
       XTC_TLS_LIBS=`$PKG_CONFIG --libs gnutls`],
      [AC_CHECK_HEADER([gnutls/gnutls.h], [],
         [AC_MSG_ERROR([--with-tls=gnutls: gnutls/gnutls.h not found])])
       XTC_TLS_LIBS="-lgnutls"])
    # tls_gnutls.c needs gnutls_set_default_priority_append.
    AC_MSG_CHECKING([for GnuTLS 3.6.3 or later])
    ac_save_CPPFLAGS=$CPPFLAGS
    CPPFLAGS="$CPPFLAGS $XTC_TLS_CFLAGS"
    AC_COMPILE_IFELSE(
      [AC_LANG_PROGRAM([[#include <gnutls/gnutls.h>]],
         [[#if GNUTLS_VERSION_NUMBER < 0x030603
           #error too old
           #endif]])],
      [AC_MSG_RESULT([yes])],
      [AC_MSG_RESULT([no])
       AC_MSG_ERROR([--with-tls=gnutls needs GnuTLS 3.6.3 or later])])
    CPPFLAGS=$ac_save_CPPFLAGS
    xtc_tls_backend=gnutls
    ;;
  wolfssl)
    AS_IF([test "x$PKG_CONFIG" != xno && $PKG_CONFIG --exists wolfssl 2>/dev/null],
      [XTC_TLS_CFLAGS=`$PKG_CONFIG --cflags wolfssl`
       XTC_TLS_LIBS=`$PKG_CONFIG --libs wolfssl`],
      [AC_CHECK_HEADER([wolfssl/ssl.h], [],
         [AC_MSG_ERROR([--with-tls=wolfssl: wolfssl/ssl.h not found])])
       XTC_TLS_LIBS="-lwolfssl"])
    xtc_tls_backend=wolfssl
    ;;
  schannel)
    # Windows-native SSPI/SChannel.  Only valid on a Windows host; the
    # backend links against secur32, crypt32, ncrypt, and bcrypt.  Reject
    # on non-Windows so the misconfiguration is loud.
    case "$host_os" in
      *mingw*|*cygwin*|*msys*|*windows*) ;;
      *) AC_MSG_ERROR([--with-tls=schannel is Windows-only (host_os=$host_os)]) ;;
    esac
    xtc_tls_backend=schannel
    XTC_TLS_LIBS="-lsecur32 -lcrypt32 -lncrypt -lbcrypt"
    ;;
  none)
    xtc_tls_backend=none
    ;;
  *)
    AC_MSG_ERROR([invalid --with-tls=$xtc_tls; use openssl, libressl, boringssl, mbedtls, gnutls, wolfssl, schannel, none, or auto])
    ;;
esac
AC_MSG_RESULT([$xtc_tls_backend])

# Exactly one XTC_TLS_BACKEND_* macro is defined; configure also exports
# XTC_TLS_BACKEND so the Makefile compiles the matching tls_<backend>.c.
AS_CASE([$xtc_tls_backend],
  [openssl],  [AC_DEFINE([XTC_TLS_BACKEND_OPENSSL],  1, [OpenSSL/LibreSSL TLS backend])],
  [mbedtls],  [AC_DEFINE([XTC_TLS_BACKEND_MBEDTLS],  1, [mbedTLS TLS backend])],
  [gnutls],   [AC_DEFINE([XTC_TLS_BACKEND_GNUTLS],   1, [GnuTLS TLS backend])],
  [wolfssl],  [AC_DEFINE([XTC_TLS_BACKEND_WOLFSSL],  1, [wolfSSL TLS backend])],
  [schannel], [AC_DEFINE([XTC_TLS_BACKEND_SCHANNEL], 1, [Windows SChannel TLS backend])],
  [none],     [AC_DEFINE([XTC_TLS_BACKEND_NONE],     1, [No TLS backend; NOSYS stubs])])

AC_SUBST([XTC_TLS_BACKEND], [$xtc_tls_backend])

# The installed xtc_version.h (dist/xtc_version.h.in) names the backends,
# the version and ucontext for a consumer, as xtc_config.h does for the
# library.
xtc_tls_backend_macro=XTC_TLS_BACKEND_`echo "$xtc_tls_backend" | tr a-z A-Z`
xtc_io_backend_macro=XTC_IO_BACKEND_`echo "$xtc_io_backend" | tr a-z A-Z`
AS_IF([test "x$xtc_have_ucontext" = xyes],
  [xtc_ucontext_define='#define XTC_HAVE_UCONTEXT 1'],
  [xtc_ucontext_define='/* #undef XTC_HAVE_UCONTEXT */'])
AC_SUBST([XTC_TLS_BACKEND_MACRO], [$xtc_tls_backend_macro])
AC_SUBST([XTC_IO_BACKEND_MACRO], [$xtc_io_backend_macro])
AC_SUBST([XTC_UCONTEXT_DEFINE], [$xtc_ucontext_define])
AC_SUBST([XTC_TLS_CFLAGS])
AC_SUBST([XTC_TLS_LIBS])

# -------------------------------------------------------------------------
# Optional: hegel property-based testing (hegeldev/hegel-rust libhegel).
#
# libhegel is the official C-ABI binding to Hegel's native engine and runs
# ENTIRELY IN-PROCESS -- generation, shrinking and the example database all
# live inside the shared library.  There is no server process, nothing to
# put on PATH, and no handshake to fail.
#
# HISTORY, so the flag's shape makes sense: this used to target
# gburd/hegel-c, which forked a `hegel` server subprocess and spoke to it
# over pipes.  That project is deprecated/read-only and its socket protocol
# was removed upstream; the two halves never interoperated, so every
# property SKIPPED at runtime for the tier's entire life while the README
# counted them as delivered coverage.  Ported to libhegel 2026-09.
#
# Detection is pkg-config (libhegel ships a hegel.pc), with an explicit
# PATH accepted for a hand-built or unpacked release artifact.  No libcbor
# and no libz: the old probe needed both for hegel-c's CBOR wire protocol,
# and an in-process library has no wire protocol.
# -------------------------------------------------------------------------
AC_ARG_WITH([hegel],
  [AS_HELP_STRING([--with-hegel@<:@=PATH@:>@],
    [Enable property-based tests against libhegel (hegeldev/hegel-rust). With no PATH, found via pkg-config. PATH is a prefix containing include/hegel.h and lib/libhegel.so.])],
  [xtc_with_hegel=$withval], [xtc_with_hegel=no])

AC_MSG_CHECKING([whether to build hegel property tests])
xtc_hegel_cflags=
xtc_hegel_libs=
xtc_hegel_pbt=no

AS_IF([test "x$xtc_with_hegel" = xno],
  [AC_MSG_RESULT([no])],

  dnl --with-hegel (no path): ask pkg-config.
  [test "x$xtc_with_hegel" = xyes],
  [AS_IF([test -n "$PKG_CONFIG" && $PKG_CONFIG --exists hegel],
     [xtc_hegel_cflags=`$PKG_CONFIG --cflags hegel`
      xtc_hegel_libs=`$PKG_CONFIG --libs hegel`
      xtc_hegel_pbt=yes
      AC_MSG_RESULT([yes (pkg-config)])],
     [AC_MSG_RESULT([no])
      AC_MSG_ERROR([--with-hegel: pkg-config cannot find hegel.  Install libhegel from hegeldev/hegel-rust, or pass --with-hegel=PREFIX.])])],

  dnl --with-hegel=PATH: an explicit prefix.
  [test -f "$xtc_with_hegel/include/hegel.h"],
  [xtc_hegel_cflags="-I$xtc_with_hegel/include"
   xtc_hegel_libs="-L$xtc_with_hegel/lib -lhegel -Wl,-rpath,$xtc_with_hegel/lib"
   xtc_hegel_pbt=yes
   AC_MSG_RESULT([yes (using $xtc_with_hegel)])],

  [AC_MSG_RESULT([no])
   AC_MSG_ERROR([--with-hegel=$xtc_with_hegel: hegel.h not found at $xtc_with_hegel/include/hegel.h])])

dnl Verify the in-process API is actually present, so a stale hegel-c
dnl install fails HERE with an explanation rather than at link time.
AS_IF([test "x$xtc_hegel_pbt" = xyes],
  [xtc_save_CFLAGS=$CFLAGS
   xtc_save_LIBS=$LIBS
   CFLAGS="$CFLAGS $xtc_hegel_cflags"
   LIBS="$LIBS $xtc_hegel_libs"
   AC_MSG_CHECKING([for the libhegel in-process API])
   AC_LINK_IFELSE(
     [AC_LANG_PROGRAM([[#include <hegel.h>]],
        [[hegel_context_t *c = hegel_context_new(); (void)hegel_context_free(c);]])],
     [AC_MSG_RESULT([yes])
      AC_DEFINE([XTC_HAVE_HEGEL], 1, [hegel property tests enabled])],
     [AC_MSG_RESULT([no])
      AC_MSG_ERROR([found hegel.h but not hegel_context_new.  This looks like the DEPRECATED gburd/hegel-c (session/server API); libxtc needs hegeldev/hegel-rust's in-process libhegel.])])
   CFLAGS=$xtc_save_CFLAGS
   LIBS=$xtc_save_LIBS])

AC_SUBST([XTC_HEGEL_CFLAGS], [$xtc_hegel_cflags])
AC_SUBST([XTC_HEGEL_LIBS],   [$xtc_hegel_libs])
AC_SUBST([XTC_HEGEL_PBT],    [$xtc_hegel_pbt])

# -------------------------------------------------------------------------
# Static (USDT) probes: src/xtc_probes.d, src/inc/xtc_probes.h, xtc_usdt(3).
#
#   no    (default) every probe macro expands to nothing: no code, no notes.
#   yes   a `dtrace` program is required.  `dtrace -h` makes the header;
#         except on macOS, `dtrace -G` post-processes the objects into
#         xtc_probes.o, which is archived into libxtc.a / linked into the
#         shared library.  FreeBSD, illumos, macOS; Linux with systemtap's
#         `dtrace` script (which adds is-enabled semaphores).
#   sdt   header-only: systemtap's <sys/sdt.h> STAP_PROBE notes, no tool and
#         no post-link step.  Linux; readable by perf, bpftrace, bcc and
#         SystemTap.  XTC_PROBE_ENABLED() is then always 1.
#   auto  yes if a working `dtrace` is found, else sdt if a systemtap
#         <sys/sdt.h> is, else no.
#
# DTRACE and DTRACEFLAGS are precious, as in PostgreSQL's configure
# (e.g. DTRACEFLAGS=-64 for a 64-bit build on illumos).
# -------------------------------------------------------------------------
AC_ARG_VAR([DTRACE], [DTrace program used by --enable-dtrace])
AC_ARG_VAR([DTRACEFLAGS], [Flags passed to $DTRACE -h / -G])
AC_ARG_ENABLE([dtrace],
  [AS_HELP_STRING([--enable-dtrace@<:@=yes|sdt|auto|no@:>@],
    [Build the USDT probes for DTrace, perf, bpftrace and SystemTap (default: no).])],
  [xtc_enable_dtrace=$enableval], [xtc_enable_dtrace=no])
xtc_probes_mode=no
xtc_probes_hdr=
xtc_probes_obj=
case "$host_os" in
  *mingw*|*cygwin*|*msys*)
    AS_IF([test "x$xtc_enable_dtrace" = xyes || test "x$xtc_enable_dtrace" = xsdt],
      [AC_MSG_ERROR([--enable-dtrace: no USDT support on Windows (ETW is the analogue)])])
    xtc_enable_dtrace=no
    ;;
esac
AS_CASE([$xtc_enable_dtrace],
  [yes|auto],
  [AS_IF([test -z "$DTRACE"], [AC_PATH_PROGS([DTRACE], [dtrace], [], [$PATH:/usr/sbin])])
   xtc_dt_ok=no
   AS_IF([test -n "$DTRACE"],
     [AC_MSG_CHECKING([whether $DTRACE -h works])
      printf 'provider xtcconftest { probe p(int); };\n' > conftest.d
      AS_IF([$DTRACE $DTRACEFLAGS -h -s conftest.d -o conftest_probes.h >/dev/null 2>&1 &&
             test -s conftest_probes.h], [xtc_dt_ok=yes])
      rm -f conftest.d conftest_probes.h
      AC_MSG_RESULT([$xtc_dt_ok])])
   AS_IF([test "x$xtc_dt_ok" = xyes],
     [xtc_probes_mode=dtrace],
     [test "x$xtc_enable_dtrace" = xyes],
     [AC_MSG_ERROR([--enable-dtrace: no working dtrace program (set DTRACE=/path/to/dtrace)])],
     [xtc_enable_dtrace=sdt-auto])])
AS_CASE([$xtc_enable_dtrace],
  [sdt|sdt-auto],
  [AC_MSG_CHECKING([for a systemtap <sys/sdt.h>])
   AC_COMPILE_IFELSE([AC_LANG_PROGRAM([[#include <sys/sdt.h>
#ifndef STAP_PROBE2
#error not the systemtap sdt.h
#endif]], [[int a = 1; long b = 2; DTRACE_PROBE2(xtcconftest, p, a, b);]])],
     [AC_MSG_RESULT([yes]); xtc_probes_mode=sdt],
     [AC_MSG_RESULT([no])
      AS_IF([test "x$xtc_enable_dtrace" = xsdt],
        [AC_MSG_ERROR([--enable-dtrace=sdt: no systemtap <sys/sdt.h> (install systemtap-sdt-dev or systemtap-sdt-devel)])])])],
  [yes|auto|no], [],
  [AC_MSG_ERROR([--enable-dtrace accepts only yes, sdt, auto or no])])
AS_CASE([$xtc_probes_mode],
  [dtrace],
  [AC_DEFINE([XTC_HAVE_DTRACE], 1,
     [Define to 1 to build the USDT probes from dtrace -h (src/xtc_probes.d).])
   xtc_probes_hdr=xtc_probes_dtrace.h
   case "$host_os" in
     *darwin*) ;;
     *)
       AC_DEFINE([XTC_PROBES_ANCHOR], 1,
         [Define to 1 when dtrace -G builds xtc_probes.o, which every probe object references.])
       xtc_probes_obj=xtc_probes.o
       ;;
   esac],
  [sdt],
  [AC_DEFINE([XTC_PROBES_SDT], 1,
     [Define to 1 to build the USDT probes from <sys/sdt.h> alone.])])
AC_MSG_CHECKING([which USDT probes to build])
AC_MSG_RESULT([$xtc_probes_mode])
AC_SUBST([XTC_PROBES_MODE], [$xtc_probes_mode])
AC_SUBST([XTC_PROBES_HDR], [$xtc_probes_hdr])
AC_SUBST([XTC_PROBES_OBJ], [$xtc_probes_obj])

# Require C11.  PG18 raised the floor; PG19 inherits.
AC_MSG_CHECKING([whether the C compiler accepts -std=c11])
saved_CFLAGS=$CFLAGS
CFLAGS="$CFLAGS -std=c11"
AC_COMPILE_IFELSE([AC_LANG_PROGRAM([[]], [[
#if __STDC_VERSION__ < 201112L
#error "C11 required"
#endif
]])],
  [AC_MSG_RESULT([yes])],
  [CFLAGS=$saved_CFLAGS
   AC_MSG_RESULT([no])
   AC_MSG_ERROR([xtc requires a C11 compiler])])

# -------------------------------------------------------------------------
# How the library reaches its thread-local variables.  Position-independent
# code calls a function for each access (__tls_get_addr, or on AArch64 the
# one a TLS descriptor names).  The initial-exec model reads an offset and
# adds the thread pointer, which is cheaper, but the
# library's whole thread-local block must then be laid out when the
# program starts: dlopen() of such a library fails on glibc unless the
# block fits in what it keeps spare, and always on musl.  Hence off by
# default.  Every object gets the flag, and both libraries are made of
# them; in a program linked with libxtc.a the linker picks a cheaper model
# still, with or without it.
# -------------------------------------------------------------------------
AC_ARG_ENABLE([initial-exec],
  [AS_HELP_STRING([--enable-initial-exec],
    [Compile with -ftls-model=initial-exec: a faster libxtc.so that programs can link but not dlopen() (default: no).])],
  [xtc_enable_initial_exec=$enableval], [xtc_enable_initial_exec=no])
XTC_TLS_MODEL_CFLAGS=
AC_MSG_CHECKING([whether to use the initial-exec thread-local model])
AC_MSG_RESULT([$xtc_enable_initial_exec])
AS_IF([test "x$xtc_enable_initial_exec" = xyes],
  [XTC_TLS_MODEL_CFLAGS=-ftls-model=initial-exec
   saved_CFLAGS=$CFLAGS
   CFLAGS="$CFLAGS -Werror $XTC_TLS_MODEL_CFLAGS"
   AC_COMPILE_IFELSE([AC_LANG_PROGRAM([[]], [[]])], [],
     [AC_MSG_ERROR([--enable-initial-exec: $CC does not accept $XTC_TLS_MODEL_CFLAGS])])
   CFLAGS=$saved_CFLAGS])
AC_SUBST([XTC_TLS_MODEL_CFLAGS])

# sync.o and preempt.o get -falign-functions=64 (XTC_ALIGN_CFLAGS in
# dist/Makefile.in): the amutex lock/unlock path's cost follows where their
# functions fall in a cache line.  -Werror makes a compiler that only warns
# about an unknown flag count as rejecting it; then the flag is left out
# (Solaris cc, xlc).
AC_MSG_CHECKING([whether the C compiler accepts -falign-functions=64])
saved_CFLAGS=$CFLAGS
CFLAGS="$CFLAGS -Werror -falign-functions=64"
AC_COMPILE_IFELSE([AC_LANG_PROGRAM([[]], [[]])],
  [XTC_ALIGN_CFLAGS=-falign-functions=64
   AC_MSG_RESULT([yes])],
  [XTC_ALIGN_CFLAGS=
   AC_MSG_RESULT([no])])
CFLAGS=$saved_CFLAGS
AC_SUBST([XTC_ALIGN_CFLAGS])

# No library function may have a stack frame over 4 KiB (XTC_FRAME_GATE
# in dist/Makefile.in, on the library's objects only).  Library code runs
# on fiber stacks, 64 KiB by default, and on macOS x86-64 the compiler's
# stack probe for a frame of N bytes (___chkstk_darwin) touches memory
# about 2N below the stack pointer, so a 30 KB frame faulted in the
# guard page of a stack it fitted.  gcc spells the error
# -Werror=frame-larger-than=N; clang wants -Wframe-larger-than=N plus
# -Werror=frame-larger-than, and each rejects the other's spelling, so
# both are tried.  A flag is kept only if it also FAILS a 5000-byte
# frame: a compiler that accepts it and checks nothing is no gate.
AC_MSG_CHECKING([for a 4 KiB stack-frame limit on the library])
XTC_FRAME_GATE=
saved_CFLAGS=$CFLAGS
for xtc_fg in "-Wframe-larger-than=4096 -Werror=frame-larger-than=4096" \
    "-Wframe-larger-than=4096 -Werror=frame-larger-than"; do
  CFLAGS="$saved_CFLAGS -Werror $xtc_fg"
  AC_COMPILE_IFELSE([AC_LANG_PROGRAM([[]], [[]])],
    [CFLAGS="$saved_CFLAGS $xtc_fg"
     AC_COMPILE_IFELSE([AC_LANG_PROGRAM([[void xtc_fg_use(char *);]],
       [[char b[5000]; xtc_fg_use(b); return b[0];]])],
       [],
       [XTC_FRAME_GATE=$xtc_fg])])
  test -n "$XTC_FRAME_GATE" && break
done
CFLAGS=$saved_CFLAGS
AS_IF([test -n "$XTC_FRAME_GATE"],
  [AC_MSG_RESULT([$XTC_FRAME_GATE])],
  [AC_MSG_RESULT([no (not checked by this compiler)])])
AC_SUBST([XTC_FRAME_GATE])

# Under -std=c11 the libc exposes only the ISO C namespace by default;
# POSIX functions (nanosleep, fdopen, etc.) need a feature-test macro.
# The library TUs get _DEFAULT_SOURCE via xtc_int.h, but the test
# programs include only the public <xtc.h> (which must not leak feature
# macros), so they would miss POSIX declarations on a strict libc like
# musl (glibc is laxer and happens to expose them anyway).  Set
# _DEFAULT_SOURCE globally: it is the right base feature level for a
# POSIX program and is a no-op where the libc already exposes POSIX.
CFLAGS="$CFLAGS -D_DEFAULT_SOURCE"
# illumos/Solaris libc ignores _DEFAULT_SOURCE: under -std=c11 it hides
# nanosleep, usleep, setenv, mkdtemp and the rest unless __EXTENSIONS__ is
# set (the library TUs get it from xtc_int.h; the tests did not, and 28
# test programs failed to compile on OmniOS r151058).
case "$host_os" in
  *solaris*|*illumos*) CFLAGS="$CFLAGS -D__EXTENSIONS__" ;;
esac

AC_SUBST([CFLAGS])

# The words of LDFLAGS that link a compiler runtime the library's objects
# call into: a sanitizer's (-fsanitize=*) or the coverage/profile counters'
# (--coverage, -fprofile-*).  The shell gates that link their own program
# against libxtc.a (a C++ program, the gdb probes) take these and nothing
# else from LDFLAGS: the rest can be wrong there (a distribution's
# -specs=...-hardened-ld forces PIE, which the non-PIE gdb probes reject).
xtc_instr_ldflags=
xtc_instr_cov=no
for xtc_w in $LDFLAGS; do
  case "$xtc_w" in
    -fsanitize=*)
      xtc_instr_ldflags="${xtc_instr_ldflags:+$xtc_instr_ldflags }$xtc_w" ;;
    --coverage|-fprofile-*)
      xtc_instr_ldflags="${xtc_instr_ldflags:+$xtc_instr_ldflags }$xtc_w"
      xtc_instr_cov=yes ;;
  esac
done
# A coverage runtime belongs to one compiler: gcc's objects call __gcov_*
# in libgcov, clang's call llvm_gcda_* in libclang_rt.profile.  A gate that
# links with another driver (clang++ against a gcc-built libxtc.a) gets
# only its own driver's runtime from --coverage, so name $CC's archive too.
AS_IF([test "$xtc_instr_cov" = yes],
  [AC_MSG_CHECKING([for the coverage runtime of $CC])
   AC_COMPILE_IFELSE([AC_LANG_PROGRAM([[#ifndef __clang__
#error not clang
#endif]], [[]])], [xtc_cc_clang=yes], [xtc_cc_clang=no])
   xtc_cov_rt=
   if test "$xtc_cc_clang" = yes; then
     xtc_rtdir=`$CC -print-runtime-dir 2>/dev/null`
     for xtc_f in "$xtc_rtdir/libclang_rt.profile-$host_cpu.a" \
         "$xtc_rtdir/libclang_rt.profile.a"; do
       if test -f "$xtc_f"; then xtc_cov_rt=$xtc_f; break; fi
     done
   else
     xtc_f=`$CC -print-file-name=libgcov.a 2>/dev/null`
     if test -f "$xtc_f"; then xtc_cov_rt=$xtc_f; fi
   fi
   AS_IF([test -n "$xtc_cov_rt"],
     [xtc_instr_ldflags="$xtc_instr_ldflags $xtc_cov_rt"
      AC_MSG_RESULT([$xtc_cov_rt])],
     [AC_MSG_RESULT([not found (a link with another compiler driver may fail)])])])
AC_SUBST([XTC_INSTR_LDFLAGS], [$xtc_instr_ldflags])
# gcc predefines no macro for --coverage (it does for the sanitizers), so a
# test that measures multi-thread scaling learns of the shared counters here.
AS_IF([test "$xtc_instr_cov" = yes],
  [AC_DEFINE([XTC_BUILD_COVERAGE], 1,
     [Define to 1 when the build links coverage/profile counters.])])

# -------------------------------------------------------------------------
# pkg-config private link flags.  These are the transitive dependencies a
# static consumer must add on the link line; pkg-config emits them under
# Libs.private and `pkg-config --static --libs xtc` surfaces them.
# -------------------------------------------------------------------------
xtc_pc_libs_private="-pthread $LIBS $uring_libs $xtc_extra_libs $XTC_TLS_LIBS $libunwind_libs"
AC_SUBST([XTC_PC_LIBS_PRIVATE], [$xtc_pc_libs_private])

# -------------------------------------------------------------------------
# Output.
# -------------------------------------------------------------------------
AC_CONFIG_FILES([Makefile:../dist/Makefile.in])
AC_CONFIG_FILES([$xtc_install_name.pc:../dist/xtc.pc.in])
AC_CONFIG_FILES([xtc_version.h:../dist/xtc_version.h.in])
AC_OUTPUT
