project('xtc', 'c',
  version : run_command('cat', meson.project_source_root() / 'dist' / 'version.in',
                       check : true).stdout().strip(),
  license : ['ISC', 'PostgreSQL'],
  default_options : [
    'c_std=c11',
    'warning_level=2',
    'b_ndebug=if-release',
  ],
  meson_version : '>=0.61.0',
)

# =============================================================================
# meson build -- AT PARITY with the autotools build (dist/configure +
# dist/Makefile.in).  Both build systems compile the same LIB_SRCS into the
# same static (and, with -Dshared=true, shared) libxtc, run the same C munit
# suite, and install the same public headers / man pages / pkg-config file.
#
# configure.ac / dist/Makefile.in remain the reference for WHAT is built;
# this file mirrors their source list and their backend/coro/TLS selection.
# The io/coro/asm sources all self-guard on the XTC_* config macros (they
# compile to empty units when their backend/arch is not selected), exactly
# as the autotools build compiles the whole list -- so meson does the same
# and lets xtc_config.h pick the active code.  Only tls_<backend>.c is
# selected by name (one per build), matching Makefile.in's TLS_OBJS.
# =============================================================================

cc = meson.get_compiler('c')
host_cpu = host_machine.cpu_family()
host_sys = host_machine.system()

# -----------------------------------------------------------------------------
# Configuration header.  Emits the SAME defines configure.ac AC_DEFINEs, from
# the same detection logic.  The source #ifdefs on these (grep src/ for
# XTC_IO_BACKEND_*, XTC_TLS_BACKEND_*, XTC_HAVE_*).
# -----------------------------------------------------------------------------
cdata = configuration_data()

# Two versions (dist/release_name.sh says why): the project version is
# the ABI level from dist/version.in, which gives the SONAME, the
# real-file name and the MAJOR/MINOR/PATCH macros; the release name
# (dist/release.in, defaulting to the ABI level) is XTC_VERSION_STRING
# and pkg-config's Version.
ver = meson.project_version()
ver_parts = ver.split('-')[0].split('.')
release_name = run_command('sh',
  meson.project_source_root() / 'dist' / 'release_name.sh',
  meson.project_source_root() / 'dist', check : true).stdout().strip()
cdata.set_quoted('XTC_VERSION_STRING', release_name)
cdata.set('XTC_VERSION_MAJOR', ver_parts[0].to_int())
cdata.set('XTC_VERSION_MINOR', ver_parts[1].to_int())
cdata.set('XTC_VERSION_PATCH', ver_parts[2].to_int())

if get_option('sched_policy')
  cdata.set('XTC_ENABLE_SCHED_POLICY', 1)
endif
if get_option('diagnostic')
  cdata.set('XTC_DIAGNOSTIC', 1)
endif
if get_option('strict_context') or get_option('diagnostic')
  cdata.set('XTC_STRICT_CONTEXT', 1)
endif

# -- pthread / platform base libs -------------------------------------------
thread_dep = dependency('threads')
platform_deps = [thread_dep]

# librt / libdl best-effort (clock_gettime, timer_create, shm_open, dladdr).
# On modern glibc these live in libc; find them only where a separate lib
# exists (mirrors configure.ac AC_SEARCH_LIBS).
foreach l : ['rt', 'dl']
  dep = cc.find_library(l, required : false)
  if dep.found()
    platform_deps += dep
  endif
endforeach

# -- backtrace substrate (execinfo / builtin unwind / libunwind) -------------
# Priority mirrors configure.ac: execinfo wins; else builtin _Unwind_Backtrace;
# else libunwind (only probed when the two above are absent).  As there,
# execinfo needs both functions and is never taken on the BSDs, whose
# backtrace_symbols_fd allocates.
have_execinfo = (host_sys not in ['freebsd', 'netbsd', 'openbsd', 'dragonfly'] and
  cc.has_header('execinfo.h') and
  cc.has_function('backtrace', prefix : '#include <execinfo.h>') and
  cc.has_function('backtrace_symbols_fd', prefix : '#include <execinfo.h>'))
if have_execinfo
  cdata.set('XTC_HAVE_EXECINFO', 1)
endif

# Valgrind client requests for fiber stacks (configure.ac: valgrind/valgrind.h).
if cc.has_header('valgrind/valgrind.h')
  cdata.set('XTC_HAVE_VALGRIND_H', 1)
endif

# mkostemp under the feature macros xtc_int.h sets (configure.ac says why
# the test takes the function's address rather than calling it).
if cc.links('''#ifndef _XOPEN_SOURCE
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
#include <fcntl.h>
int main(void)
{
	char t[] = "/tmp/xtcXXXXXX";
	int (*fp)(char *, int) = mkostemp;
	return fp(t, O_CLOEXEC) < 0;
}''',
  name : 'mkostemp')
  cdata.set('XTC_HAVE_MKOSTEMP', 1)
endif

have_builtin_unwind = cc.links('''#include <unwind.h>
  static _Unwind_Reason_Code cb(struct _Unwind_Context *c, void *a)
  { (void)a; (void)_Unwind_GetIP(c); return _URC_NO_REASON; }
  int main(void){ (void)_Unwind_Backtrace(cb, 0); return 0; }''',
  name : '_Unwind_Backtrace')

use_libunwind = false
use_builtin_unwind = false
if not have_execinfo
  if have_builtin_unwind
    use_builtin_unwind = true
  else
    libunwind_dep = dependency('libunwind', required : false)
    if libunwind_dep.found()
      use_libunwind = true
      platform_deps += libunwind_dep
    endif
  endif
endif
if use_libunwind
  cdata.set('XTC_HAVE_LIBUNWIND', 1)
endif
if use_builtin_unwind
  cdata.set('XTC_HAVE_BUILTIN_UNWIND', 1)
endif
if use_libunwind or use_builtin_unwind
  if cc.has_function('dladdr', prefix : '#define _GNU_SOURCE\n#include <dlfcn.h>')
    cdata.set('XTC_HAVE_DLADDR', 1)
  endif
endif

# -- ucontext (default coroutine substrate; musl omits it) -------------------
if cc.has_function('swapcontext', prefix : '#include <ucontext.h>')
  cdata.set('XTC_HAVE_UCONTEXT', 1)
endif

# -- liburing detection (for the uring io backend) ---------------------------
uring_dep = dependency('', required : false)
have_uring = false
liburing_path = get_option('liburing')
if liburing_path != ''
  # Explicit prefix: honour its pkgconfig, else header+lib under it.
  uring_dep = dependency('liburing', required : false,
    dirs : [liburing_path / 'lib' / 'pkgconfig'])
  if not uring_dep.found()
    uring_dep = declare_dependency(
      include_directories : include_directories(liburing_path / 'include'),
      dependencies : cc.find_library('uring', dirs : [liburing_path / 'lib']))
  endif
  have_uring = true
else
  uring_dep = dependency('liburing', required : false)
  if not uring_dep.found()
    if cc.has_header('liburing.h')
      luring = cc.find_library('uring', required : false, has_headers : ['liburing.h'])
      if luring.found()
        uring_dep = luring
        have_uring = true
      endif
    endif
  else
    have_uring = true
  endif
endif

have_epoll = cc.has_header('sys/epoll.h')
have_kqueue = cc.has_header('sys/event.h')

# -- I/O backend selection (mirrors configure.ac case logic) -----------------
io_backend = get_option('io-backend')
if io_backend == 'auto'
  if host_sys == 'windows'
    io_backend = 'iocp'
  elif host_sys == 'sunos'
    io_backend = 'solaris'
  elif host_sys == 'aix'
    io_backend = 'aix'
  elif have_uring
    io_backend = 'uring'
  elif have_epoll
    io_backend = 'epoll'
  elif have_kqueue
    io_backend = 'kqueue'
  else
    io_backend = 'poll'
  endif
else
  if io_backend == 'uring' and not have_uring
    error('io-backend=uring requires liburing (set -Dliburing=PATH)')
  elif io_backend == 'epoll' and not have_epoll
    error('io-backend=epoll requires <sys/epoll.h>')
  elif io_backend == 'kqueue' and not have_kqueue
    error('io-backend=kqueue requires <sys/event.h>')
  endif
endif

io_macro = {
  'epoll'   : 'XTC_IO_BACKEND_EPOLL',
  'poll'    : 'XTC_IO_BACKEND_POLL',
  'uring'   : 'XTC_IO_BACKEND_URING',
  'kqueue'  : 'XTC_IO_BACKEND_KQUEUE',
  'iocp'    : 'XTC_IO_BACKEND_IOCP',
  'solaris' : 'XTC_IO_BACKEND_SOLARIS',
  'aix'     : 'XTC_IO_BACKEND_AIX',
  'select'  : 'XTC_IO_BACKEND_SELECT',
  'sim'     : 'XTC_IO_BACKEND_SIM',
}
cdata.set(io_macro[io_backend], 1)

lib_deps = platform_deps
if io_backend == 'uring'
  lib_deps += uring_dep
endif

# Windows / Solaris extra platform libs (mirrors XTC_PLATFORM_LIBS).
if host_sys == 'windows'
  foreach l : ['ws2_32', 'ntdll', 'dbghelp', 'synchronization', 'advapi32']
    lib_deps += cc.find_library(l, required : false)
  endforeach
elif host_sys == 'sunos'
  foreach l : ['socket', 'nsl', 'kstat', 'lgrp']
    lib_deps += cc.find_library(l, required : false)
  endforeach
endif

# -- attached-compute (accel) ------------------------------------------------
accel_opt = get_option('accel')
have_accel = false
if accel_opt != 'no'
  # FreeBSD and illumos need no header (see dist/configure.ac).
  have_accel = host_sys == 'freebsd' or host_sys == 'sunos' or cc.has_header('linux/dma-buf.h') or cc.has_header('drm/drm.h') or cc.has_header('libdrm/drm.h')
  if accel_opt == 'yes' and not have_accel
    error('accel=yes: no pollable accelerator fence support on this platform')
  endif
endif
if have_accel
  cdata.set('XTC_HAVE_ACCEL', 1)
  libdrm_dep = dependency('libdrm', required : false)
  if libdrm_dep.found()
    cdata.set('XTC_HAVE_LIBDRM', 1)
    lib_deps += libdrm_dep
  endif
endif

# -- TLS backend selection (mirrors configure.ac) ----------------------------
tls_opt = get_option('tls')
tls_backend = 'none'
tls_dep = dependency('', required : false)

if tls_opt == 'auto'
  ossl = dependency('openssl', required : false)
  if ossl.found()
    tls_backend = 'openssl'
    tls_dep = ossl
  elif cc.has_header('openssl/ssl.h') and cc.find_library('ssl', required : false).found()
    tls_backend = 'openssl'
    tls_dep = declare_dependency(dependencies : [
      cc.find_library('ssl'), cc.find_library('crypto')])
  endif
elif tls_opt == 'openssl' or tls_opt == 'libressl' or tls_opt == 'boringssl'
  ossl = dependency('openssl', required : false)
  if ossl.found()
    tls_dep = ossl
  else
    tls_dep = declare_dependency(dependencies : [
      cc.find_library('ssl', has_headers : ['openssl/ssl.h']),
      cc.find_library('crypto')])
  endif
  tls_backend = 'openssl'  # boringssl/libressl share tls_openssl.c
elif tls_opt == 'mbedtls'
  md = dependency('mbedtls', required : false)
  if md.found()
    tls_dep = declare_dependency(dependencies : [md,
      cc.find_library('mbedx509'), cc.find_library('mbedcrypto')])
  else
    tls_dep = declare_dependency(dependencies : [
      cc.find_library('mbedtls', has_headers : ['mbedtls/ssl.h']),
      cc.find_library('mbedx509'), cc.find_library('mbedcrypto')])
  endif
  tls_backend = 'mbedtls'
elif tls_opt == 'gnutls'
  gt = dependency('gnutls', required : false)
  tls_dep = gt.found() ? gt : declare_dependency(dependencies :
    cc.find_library('gnutls', has_headers : ['gnutls/gnutls.h']))
  # tls_gnutls.c needs gnutls_set_default_priority_append.
  if not cc.compiles('''#include <gnutls/gnutls.h>
      #if GNUTLS_VERSION_NUMBER < 0x030603
      #error too old
      #endif
      int main(void) { return 0; }''', dependencies : tls_dep,
      name : 'GnuTLS 3.6.3 or later')
    error('tls=gnutls needs GnuTLS 3.6.3 or later')
  endif
  tls_backend = 'gnutls'
elif tls_opt == 'wolfssl'
  ws = dependency('wolfssl', required : false)
  tls_dep = ws.found() ? ws : declare_dependency(dependencies :
    cc.find_library('wolfssl', has_headers : ['wolfssl/ssl.h']))
  tls_backend = 'wolfssl'
elif tls_opt == 'schannel'
  if host_sys != 'windows'
    error('tls=schannel is Windows-only')
  endif
  tls_dep = declare_dependency(dependencies : [
    cc.find_library('secur32'), cc.find_library('crypt32'),
    cc.find_library('ncrypt'), cc.find_library('bcrypt')])
  tls_backend = 'schannel'
endif

tls_macro = {
  'openssl'  : 'XTC_TLS_BACKEND_OPENSSL',
  'mbedtls'  : 'XTC_TLS_BACKEND_MBEDTLS',
  'gnutls'   : 'XTC_TLS_BACKEND_GNUTLS',
  'wolfssl'  : 'XTC_TLS_BACKEND_WOLFSSL',
  'schannel' : 'XTC_TLS_BACKEND_SCHANNEL',
  'none'     : 'XTC_TLS_BACKEND_NONE',
}
cdata.set(tls_macro[tls_backend], 1)
if tls_backend != 'none'
  lib_deps += tls_dep
endif

# -- USDT probes (mirrors configure --enable-dtrace; see xtc_usdt(3)) ---------
# 'yes' needs a dtrace program: dtrace -h makes the header and, except on
# macOS, dtrace -G post-processes the objects into xtc_probes.o.  'sdt' uses
# the systemtap <sys/sdt.h> alone.  'auto' picks yes, else sdt, else no.
dtrace_opt = get_option('dtrace')
probes_mode = 'no'
dtrace_prog = disabler()
if dtrace_opt != 'no' and host_sys == 'windows'
  if dtrace_opt in ['yes', 'sdt']
    error('-Ddtrace: no USDT support on Windows (ETW is the analogue)')
  endif
elif dtrace_opt in ['yes', 'auto']
  dtrace_prog = find_program('dtrace', dirs : ['/usr/sbin'],
    required : dtrace_opt == 'yes')
  if dtrace_prog.found()
    probes_mode = 'dtrace'
  endif
endif
if probes_mode == 'no' and dtrace_opt in ['sdt', 'auto'] and host_sys != 'windows'
  if cc.compiles('''#include <sys/sdt.h>
      #ifndef STAP_PROBE2
      #error not the systemtap sdt.h
      #endif
      int f(int a) { DTRACE_PROBE1(xtcconftest, p, a); return a; }''',
      name : 'systemtap <sys/sdt.h>')
    probes_mode = 'sdt'
  elif dtrace_opt == 'sdt'
    error('-Ddtrace=sdt: no systemtap <sys/sdt.h> (systemtap-sdt-dev / -devel)')
  endif
endif
probes_g = probes_mode == 'dtrace' and host_sys != 'darwin'
if probes_mode == 'dtrace'
  cdata.set('XTC_HAVE_DTRACE', 1)
  if probes_g
    cdata.set('XTC_PROBES_ANCHOR', 1)
  endif
elif probes_mode == 'sdt'
  cdata.set('XTC_PROBES_SDT', 1)
endif

# configure.ac's XTC_BUILD_COVERAGE: gcc predefines no macro for coverage.
if get_option('b_coverage')
  cdata.set('XTC_BUILD_COVERAGE', 1)
endif

xtc_config_h = configure_file(
  output : 'xtc_config.h',
  configuration : cdata,
)

# The installed xtc_version.h: the version, the backends and ucontext for
# a consumer (mirrors configure.ac's XTC_*_MACRO substitutions).
vdata = configuration_data()
vdata.set('XTC_VERSION_MAJOR', ver_parts[0].to_int())
vdata.set('XTC_VERSION_MINOR', ver_parts[1].to_int())
vdata.set('XTC_VERSION_PATCH', ver_parts[2].to_int())
vdata.set('XTC_RELEASE_NAME', release_name)
vdata.set('XTC_TLS_BACKEND_MACRO', tls_macro[tls_backend])
vdata.set('XTC_IO_BACKEND_MACRO', io_macro[io_backend])
vdata.set('XTC_UCONTEXT_DEFINE', cdata.has('XTC_HAVE_UCONTEXT')
  ? '#define XTC_HAVE_UCONTEXT 1' : '/* #undef XTC_HAVE_UCONTEXT */')
xtc_version_h = configure_file(
  input : 'dist/xtc_version.h.in',
  output : 'xtc_version.h',
  configuration : vdata,
  install : true,
  install_dir : get_option('includedir'),
)

message('xtc meson: io-backend=' + io_backend + ' tls=' + tls_backend
  + ' accel=' + (have_accel ? 'yes' : 'no') + ' usdt=' + probes_mode)

# -----------------------------------------------------------------------------
# Library sources.  Mirrors dist/Makefile.in LIB_SRCS.  All io/coro/asm files
# are compiled (they self-guard on the config macros); one tls_<backend>.c is
# selected by name via TLS_OBJS.
# -----------------------------------------------------------------------------
inc = include_directories('src/inc')

lib_sources = files(
  'src/xtc_version.c',
  'src/xtc_strerror.c',
  'src/os/os_alloc.c',
  'src/os/os_env.c',
  'src/os/os_errno.c',
  'src/os/os_rand.c',
  'src/os/os_str.c',
  'src/os/os_time.c',
  'src/os/os_thread.c',
  'src/os/os_tls.c',
  'src/os/os_mutex.c',
  'src/os/os_cpu.c',
  'src/os/os_topo.c',
  'src/os/os_mem.c',
  'src/os/os_futex.c',
  'src/os/os_tuning.c',
  'src/os/os_crypto.c',
  'src/os/os_pkey.c',
  'src/os/os_backtrace.c',
  'src/os/os_file.c',
  'src/io/io_common.c',
  'src/io/io_bdev.c',
  'src/io/io_net.c',
  'src/io/io_poll.c',
  'src/io/io_epoll.c',
  'src/io/io_uring.c',
  'src/io/io_kqueue.c',
  'src/io/io_iocp.c',
  'src/io/io_solaris.c',
  'src/io/io_aix.c',
  'src/io/io_select.c',
  'src/io/io_sim.c',
  'src/evt/loop.c',
  'src/evt/sched.c',
  'src/evt/task.c',
  'src/evt/timer.c',
  'src/evt/coro_uctx.c',
  'src/evt/coro_fctx.c',
  'src/evt/coro_winfiber.c',
  'src/evt/exec.c',
  'src/evt/sim.c',
  'src/ptc/res.c',
  'src/ptc/chan.c',
  'src/ptc/proc.c',
  'src/ptc/future.c',
  'src/ptc/dispatch.c',
  'src/ptc/log.c',
  'src/ptc/batch.c',
  'src/ptc/cfg.c',
  'src/ptc/inject.c',
  'src/ptc/pdict.c',
  'src/ptc/stats.c',
  'src/ptc/tail.c',
  'src/ptc/slab.c',
  'src/ptc/slab_reaper.c',
  'src/ptc/blocking.c',
  'src/ptc/accel.c',
  'src/ptc/alloc_audit.c',
  'src/ptc/mctx.c',
  'src/ptc/rcu.c',
  'src/ptc/par.c',
  'src/ptc/thrd_wait.c',
  'src/ptc/thread.c',
  'src/ptc/chash.c',
  'src/ptc/cskip.c',
  'src/ptc/prob.c',
  'src/ptc/dio_sched.c',
  'src/ptc/iosched.c',
  'src/ptc/dump.c',
  'src/ptc/aio.c',
  'src/ptc/fswatch.c',
  'src/orc/sup.c',
  'src/orc/reg.c',
  'src/orc/svr.c',
  'src/orc/fsm.c',
  'src/orc/saga.c',
  'src/orc/pg.c',
  'src/orc/pool.c',
  'src/orc/stream.c',
  'src/orc/credit.c',
  'src/orc/xproc.c',
  'src/orc/launch.c',
  'src/orc/app.c',
  'src/orc/tnt.c',
  'src/orc/osproc.c',
  'src/ptc/lock_lr.c',
  'src/ptc/lock_lw.c',
  'src/ptc/lock_mgr.c',
  # Coroutine + preempt assembly.  Each .S self-guards on the target arch,
  # so the whole set is compiled and the non-matching ones are empty.
  'src/os/asm/fctx_x86_64_sysv.S',
  'src/os/asm/fctx_x86_64_sysv_macho.S',
  'src/os/asm/fctx_x86_64_ms_pe.S',
  'src/os/asm/fctx_aarch64_aapcs.S',
  'src/os/asm/fctx_aarch64_aapcs_macho.S',
  'src/os/asm/fctx_aarch64_ms_pe.S',
  'src/os/asm/fctx_ppc64le_elfv2.S',
  'src/os/asm/fctx_riscv64_lp64d.S',
  'src/os/asm/fctx_arm_aapcs.S',
  'src/os/asm/fctx_s390x_zabi.S',
  'src/os/asm/fctx_sparc64_sysv.S',
  'src/os/asm/preempt_trampoline_x86_64.S',
  'src/os/asm/preempt_trampoline_aarch64.S',
)

# The one selected TLS backend source (mirrors TLS_OBJS = tls_@BACKEND@.o).
lib_sources += files('src/io/tls_' + tls_backend + '.c', 'src/io/tls_fd.c')

# CFLAGS: match dist/Makefile.in.  -DXTC_BUILDING_DLL always on (no-op off
# Windows).  -D_DEFAULT_SOURCE is added globally by configure so public
# headers see POSIX under -std=c11.  -Wpedantic to match the autotools warn
# set; the .S files are excluded from -Wpedantic by the assembler anyway.
xtc_c_args = ['-DXTC_BUILDING_DLL', '-D_DEFAULT_SOURCE', '-Wpedantic',
  # No deprecated libxtc name in the tree (docs/deprecations.md).
  '-Werror=deprecated-declarations']

# No library function may have a stack frame over 4 KiB, as in
# dist/configure.ac (XTC_FRAME_GATE), which says why and why two
# spellings: the first that compiles an empty program and REJECTS a
# 5000-byte frame is used.  Library targets only (xtc_lib_c_args); the
# tests keep xtc_c_args.
xtc_frame_gate = []
foreach fg : [['-Wframe-larger-than=4096', '-Werror=frame-larger-than=4096'],
              ['-Wframe-larger-than=4096', '-Werror=frame-larger-than']]
  if cc.compiles('int xtc_fg_ok;', args : ['-Werror'] + fg,
      name : 'frame limit ' + fg[1]) and \
     not cc.compiles('''void xtc_fg_use(char *);
       int xtc_fg(void) { char b[5000]; xtc_fg_use(b); return b[0]; }''',
      args : fg, name : 'frame limit rejects 5000 bytes')
    xtc_frame_gate = fg
    break
  endif
endforeach
xtc_lib_c_args = xtc_c_args + xtc_frame_gate

# -Dinitial_exec: see --enable-initial-exec in dist/configure.ac.
if get_option('initial_exec')
  if not cc.has_argument('-ftls-model=initial-exec')
    error('initial_exec: the compiler does not accept -ftls-model=initial-exec')
  endif
  xtc_lib_c_args += '-ftls-model=initial-exec'
endif

build_shared = get_option('shared')
# A sim build is the deterministic-simulation test library: it installs as
# libxtc-sim.a with xtc-sim.pc, beside a native libxtc in the same prefix,
# static only (mirrors XTC_INSTALL_NAME in dist/configure.ac).
lib_name = io_backend == 'sim' ? 'xtc-sim' : 'xtc'
if io_backend == 'sim' and build_shared
  error('io-backend=sim builds the static test library libxtc-sim.a only; drop -Dshared=true')
endif

# ELF version script (dist/libxtc.map) restricts the shared-lib exported ABI
# to the public xtc_* / __xtc_* surface, hiding the internal __os_* layer --
# mirrors XTC_SHLIB_LDFLAGS' -Wl,--version-script in dist/configure.ac.  Only
# the ELF (GNU ld) style is wired here; Darwin/Windows use their own paths in
# the autotools build and are not meson targets on this workstream.
xtc_shared_link_args = []
if build_shared and host_sys not in ['darwin', 'windows']
  xtc_shared_link_args += '-Wl,--version-script=@0@'.format(
    meson.project_source_root() / 'dist' / 'libxtc.map')
endif
# FreeBSD: keep a dlopened libxtc.so mapped after dlclose, so its fork
# handlers never outlive its text (dist/configure.ac says why).
if build_shared and host_sys == 'freebsd'
  xtc_shared_link_args += '-Wl,-z,nodelete'
endif

probes_sh = files('dist/xtc_probes.sh')
probes_d = files('src/xtc_probes.d')
lib_gen = [xtc_config_h]
if probes_mode == 'dtrace'
  lib_gen += custom_target('xtc_probes_dtrace.h',
    input : probes_d,
    output : 'xtc_probes_dtrace.h',
    command : ['sh', probes_sh, 'header', dtrace_prog, '@INPUT@', '@OUTPUT@'],
  )
endif

# sync.c and preempt.c are compiled with -falign-functions=64 where the
# compiler has it (XTC_ALIGN_CFLAGS in dist/Makefile.in): the amutex
# lock/unlock path's cost follows where their functions fall in a cache
# line.  c_args are per target, so the two files compile in an internal
# library of their own and its objects go into libxtc.
xtc_align_objlib = static_library('xtc_align_objs',
  sources : [files('src/ptc/sync.c', 'src/ptc/preempt.c'), lib_gen],
  include_directories : inc,
  c_args : xtc_lib_c_args + cc.get_supported_arguments('-falign-functions=64'),
  dependencies : lib_deps,
)
align_objects = xtc_align_objlib.extract_all_objects(recursive : false)

# With dtrace -G the probe objects must be post-processed before they are
# archived or linked, so compile them once into an internal library, run
# dtrace -G over its objects, and build the real libraries from those
# objects plus xtc_probes.o (PostgreSQL's meson build does the same).
lib_objects = [align_objects]
lib_srcs_final = [lib_sources, lib_gen]
if probes_g
  xtc_objlib = static_library('xtc_probes_objs',
    sources : [lib_sources, lib_gen],
    include_directories : inc,
    c_args : xtc_lib_c_args,
    dependencies : lib_deps,
  )
  xtc_probes_o = custom_target('xtc_probes.o',
    input : [xtc_objlib.extract_all_objects(recursive : false), align_objects],
    depend_files : probes_d,
    output : 'xtc_probes.o',
    command : ['env', 'CC=' + cc.cmd_array()[0], 'sh', probes_sh, 'object',
      dtrace_prog, probes_d, '@OUTPUT@', '@INPUT@'],
  )
  lib_objects = [xtc_objlib.extract_all_objects(recursive : false), align_objects,
    xtc_probes_o]
  lib_srcs_final = [xtc_probes_o, lib_gen]
endif

if build_shared
  xtc_lib = both_libraries('xtc',
    sources : lib_srcs_final,
    objects : lib_objects,
    include_directories : inc,
    c_args : xtc_lib_c_args,
    link_args : xtc_shared_link_args,
    dependencies : lib_deps,
    version : meson.project_version(),
    soversion : ver_parts[0],
    install : true,
  )
  xtc_static = xtc_lib.get_static_lib()
else
  xtc_lib = static_library(lib_name,
    sources : lib_srcs_final,
    objects : lib_objects,
    include_directories : inc,
    c_args : xtc_lib_c_args,
    dependencies : lib_deps,
    install : true,
  )
  xtc_static = xtc_lib
endif

# -----------------------------------------------------------------------------
# Public headers -- full LIB_HDRS_PUBLIC set from dist/Makefile.in.
# -----------------------------------------------------------------------------
install_headers(
  'src/inc/xtc.h',
  'src/inc/xtc_base.h',
  'src/inc/xtc_export.h',
  'src/inc/xtc_atomic.h',
  'src/inc/xtc_compiler.h',
  'src/inc/xtc_runtime.h',
  'src/inc/xtc_aio.h',
  'src/inc/xtc_alloc_audit.h',
  'src/inc/xtc_app.h',
  'src/inc/xtc_async.h',
  'src/inc/xtc_bdev.h',
  'src/inc/xtc_blocking.h',
  'src/inc/xtc_accel.h',
  'src/inc/xtc_batch.h',
  'src/inc/xtc_cfg.h',
  'src/inc/xtc_chan.h',
  'src/inc/xtc_dio_sched.h',
  'src/inc/xtc_dump.h',
  'src/inc/xtc_exec.h',
  'src/inc/xtc_fs.h',
  'src/inc/xtc_inject.h',
  'src/inc/xtc_inspect.h',
  'src/inc/xtc_io.h',
  'src/inc/xtc_iosched.h',
  'src/inc/xtc_lockmgr.h',
  'src/inc/xtc_log.h',
  'src/inc/xtc_loop.h',
  'src/inc/xtc_sched.h',
  'src/inc/xtc_sim.h',
  'src/inc/xtc_lrlock.h',
  'src/inc/xtc_lwlock.h',
  'src/inc/xtc_mctx.h',
  'src/inc/xtc_mem.h',
  'src/inc/xtc_net.h',
  'src/inc/xtc_orc.h',
  'src/inc/xtc_osproc.h',
  'src/inc/xtc_pdict.h',
  'src/inc/xtc_preempt.h',
  'src/inc/xtc_preempt_involuntary.h',
  'src/inc/xtc_pkey.h',
  'src/inc/xtc_proc.h',
  'src/inc/xtc_rcu.h',
  'src/inc/xtc_recovery.h',
  'src/inc/xtc_chash.h',
  'src/inc/xtc_cskip.h',
  'src/inc/xtc_prob.h',
  'src/inc/xtc_reg.h',
  'src/inc/xtc_res.h',
  'src/inc/xtc_slab.h',
  'src/inc/xtc_stats.h',
  'src/inc/xtc_tail.h',
  'src/inc/xtc_svr.h',
  'src/inc/xtc_fsm.h',
  'src/inc/xtc_saga.h',
  'src/inc/xtc_pg.h',
  'src/inc/xtc_pool.h',
  'src/inc/xtc_stream.h',
  'src/inc/xtc_credit.h',
  'src/inc/xtc_xproc.h',
  'src/inc/xtc_launch.h',
  'src/inc/xtc_sync.h',
  'src/inc/xtc_future.h',
  'src/inc/xtc_dispatch.h',
  'src/inc/xtc_tailcall.h',
  'src/inc/xtc_tls.h',
  'src/inc/xtc_par.h',
  'src/inc/xtc_thread.h',
  'src/inc/xtc_tnt.h',
  'src/inc/xtc_trace.h',
)

# pkg-config metadata.  Mirrors dist/xtc.pc.in.
pkg = import('pkgconfig')
pkg.generate(
  name : lib_name,
  description : 'High-performance async/concurrency runtime for C (' + io_backend + ' backend)',
  url : 'https://codeberg.org/gregburd/libxtc',
  version : release_name,
  libraries : xtc_lib,
  subdirs : '.',
)

# -----------------------------------------------------------------------------
# Man pages.  Install man3/ + man7/ (mirrors `make install`), minus the
# __os_*.3 pages of the internal OS layer, which a consumer may not call.
# -----------------------------------------------------------------------------
install_subdir('man/man3', install_dir : 'share/man', strip_directory : false,
  exclude_files : run_command('sh', '-c', 'cd "$1" && ls __*.3', 'sh',
    meson.project_source_root() / 'man' / 'man3', check : true)
    .stdout().strip().split('\n'))
install_subdir('man/man7', install_dir : 'share/man', strip_directory : false)
# One `.so` link per function name a page's NAME section lists, so
# `man 3 xtc_proc_spawn` resolves with no whatis index
# (dist/install_manlinks.sh; test/dist/test_man_links.sh checks it).
meson.add_install_script('sh',
  meson.project_source_root() / 'dist' / 'install_manlinks.sh',
  meson.project_source_root() / 'man' / 'man3',
  get_option('mandir') / 'man3')

# -----------------------------------------------------------------------------
# Tests -- the C munit suite (TESTS_C).  Shell gates / PBT / sim are run via
# the autotools `make check`; see test/meson.build for what is wired here.
# -----------------------------------------------------------------------------
subdir('test')
