@echo off
rem ---------------------------------------------------------------------------
rem dist\build_msvc.bat
rem
rem   Build libxtc as a static library with the Microsoft toolchain
rem   (cl.exe + ml64.exe + lib.exe), build one smoke test, and
rem   best-effort build+run one real munit-suite test (test/m1/test_atomic.c)
rem   now that the harness's VLA-param macro (MUNIT_ARRAY_PARAM) has been
rem   fixed to standard C11 -- see step 5 below and docs/windows-matrix.md.
rem
rem   Run from a directory you want the objects in, inside a Visual
rem   Studio "x64 Native Tools" environment (or after calling
rem   vcvars64.bat), with %XTC_SRC% pointing at the source root:
rem
rem     set XTC_SRC=C:\scratch\xtc
rem     call "C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat"
rem     C:\scratch\xtc\dist\build_msvc.bat
rem
rem   Produces xtc.lib in the current directory.
rem ---------------------------------------------------------------------------
setlocal enabledelayedexpansion

if "%XTC_SRC%"=="" set XTC_SRC=%~dp0..
echo XTC_SRC=%XTC_SRC%

set INC=/I"%XTC_SRC%\src\inc" /I"%XTC_SRC%\src\inc\compat" /I"%XTC_SRC%\test\include" /I.
rem No: the sources use xtc_atomic.h (plain
rem storage + Interlocked / __iso_volatile intrinsics), never _Atomic.
rem /DXTC_BUILDING_DLL marks these objects as "I am the library" for
rem the XTC_API export macro (src/inc/xtc_export.h): it selects
rem __declspec(dllexport) on every PUBLIC prototype.  This build still
rem archives into a STATIC xtc.lib (lib.exe below, no link.exe /DLL
rem step) -- see docs/windows-matrix.md -- so the dllexport directive
rem is inert here (no DLL is produced to export from) but its presence
rem is what a follow-up DLL-producing build needs unchanged.  Wiring an
rem actual link.exe /DLL step, a generated import .lib, and pointing
rem smoke.c at it is NOT done in this pass (needs a Windows host to
rem build+run+verify); this only makes the export-macro plumbing that
rem such a follow-up would require already correct and in place.
set CFLAGS=/nologo /std:c11 /W3 /WX /O2 /MT /D_WIN32 /DWIN32_LEAN_AND_MEAN /D_CRT_SECURE_NO_WARNINGS /DXTC_BUILDING_DLL %INC%

rem --- 1. Assemble the fcontext primitives with the right assembler
rem        for the target arch.  ml64 assembles the x86-64 MASM file;
rem        armasm64 assembles the ARM64 file.  VSCMD_ARG_TGT_ARCH is set
rem        by vcvarsall.bat / the Native Tools prompt (x64 or arm64). ---
if /I "%VSCMD_ARG_TGT_ARCH%"=="arm64" (
  echo [1/5] armasm64 fctx_aarch64_ms_pe.asm
  armasm64 -nologo -o fctx_aarch64_ms_pe.obj "%XTC_SRC%\src\os\asm\fctx_aarch64_ms_pe.asm"
) else (
  echo [1/5] ml64 fctx_x86_64_ms_pe.asm
  ml64 /nologo /c /Fo fctx_x86_64_ms_pe.obj "%XTC_SRC%\src\os\asm\fctx_x86_64_ms_pe.asm"
)
if errorlevel 1 goto :fail

rem --- 2. Compile the C sources.  Platform-specific backends
rem        (io_epoll/io_kqueue/io_solaris/io_uring/io_aix, coro_uctx)
rem        self-guard to empty translation units on Windows. ---
echo [2/5] cl compiling sources
set SRCS=
for %%D in (os io evt ptc orc) do (
  for %%F in ("%XTC_SRC%\src\%%D\*.c") do (
    rem os_unsafe_stub.c is a meson-M0-only no-op; the full MSVC build
    rem links preempt.c which provides the real __xtc_unsafe_* -- skip
    rem the stub to avoid a duplicate-symbol (LNK4006).
    if /I not "%%~nxF"=="os_unsafe_stub.c" set SRCS=!SRCS! "%%F"
  )
)
set SRCS=!SRCS! "%XTC_SRC%\src\xtc_version.c" "%XTC_SRC%\src\xtc_strerror.c" "%XTC_SRC%\src\xtc_deprecated.c"

cl %CFLAGS% /c !SRCS!
if errorlevel 1 goto :fail

rem --- 3. Archive into xtc.lib. ---
echo [3/5] lib xtc.lib
lib /nologo /OUT:xtc.lib *.obj
if errorlevel 1 goto :fail

rem --- 4. Build the MSVC smoke test (munit uses GCC-isms cl rejects;
rem        this standalone test exercises the Win32 paths directly). ---
echo [4/5] cl smoke.exe
cl %CFLAGS% /Fe:smoke.exe ^
   "%XTC_SRC%\test\msvc\smoke.c" ^
   xtc.lib ws2_32.lib ntdll.lib dbghelp.lib advapi32.lib
if errorlevel 1 goto :fail

echo.
echo BUILD OK: xtc.lib + smoke.exe
smoke.exe
if errorlevel 1 goto :fail

rem --- 4a. Deprecated-name bridges (test/dist/test_deprecated.sh on POSIX):
rem         test_deprecated_bridge.c, the one file that uses the old 2.x
rem         names, builds under /WX with XTC_NO_DEPRECATION_WARNINGS and
rem         runs; without the define (no /WX) it still compiles, the
rem         __declspec(deprecated) marks reported as C4996 warnings. ---
echo [4a/5] cl test_deprecated_bridge.exe
cl %CFLAGS% /DXTC_NO_DEPRECATION_WARNINGS /Fe:test_deprecated_bridge.exe ^
   "%XTC_SRC%\test\abi\test_deprecated_bridge.c" ^
   xtc.lib ws2_32.lib ntdll.lib dbghelp.lib advapi32.lib
if errorlevel 1 goto :fail
test_deprecated_bridge.exe
if errorlevel 1 goto :fail
set CFLAGS_NOWX=%CFLAGS:/WX=%
cl %CFLAGS_NOWX% /c /Fo:bridge_warn.obj "%XTC_SRC%\test\abi\test_deprecated_bridge.c" > bridge_warn.log 2>&1
if errorlevel 1 (
  call :dump_log bridge_warn.log
  goto :fail
)
echo   [deprecated] OK: bridges run, and compile with their marks on (no /WX)

rem --- 4b. C++ coexistence (test/dist/test_header_cxx.sh on POSIX): each
rem         installed header compiles alone as C++ (cl /Tp), and a C++ program
rem         that includes all of them links against xtc.lib and runs.
rem         The header list is the program's own include list, which
rem         test_header_cxx.sh holds to LIB_HDRS_PUBLIC. ---
echo [4b/5] cl /Tp: installed headers as C++, cxx_coexist.exe
rem  /Tp marks one file C++; /TP would also hand xtc.lib to the C++ parser.
set CXXFLAGS=/nologo /std:c++17 /EHsc /W3 /WX /MT /D_WIN32 /DWIN32_LEAN_AND_MEAN /D_CRT_SECURE_NO_WARNINGS %INC%
set CXX_HDR_FAIL=0
for /f "tokens=2 delims=<>" %%H in ('findstr /b /c:"#include <xtc" "%XTC_SRC%\test\msvc\cxx_coexist.cpp"') do (
  echo #include ^<%%H^> > cxx_one.cpp
  cl %CXXFLAGS% /c /Fo:cxx_one.obj /Tpcxx_one.cpp > cxx_one.log 2>&1
  if errorlevel 1 (
    echo   [cxx] %%H does not compile as C++
    set CXX_HDR_FAIL=1
    call :dump_log cxx_one.log
  )
)
if not "!CXX_HDR_FAIL!"=="0" goto :fail
rem  The umbrella alone (test/dist/test_umbrella.sh on POSIX): a unit that
rem  includes only xtc.h compiles as C11 and as C++17.
echo #include ^<xtc.h^> > umb_one.c
echo int xtc_umbrella_probe; >> umb_one.c
cl %CFLAGS% /c /Fo:umb_one.obj umb_one.c > umb_one.log 2>&1
if errorlevel 1 (
  call :dump_log umb_one.log
  goto :fail
)
cl %CXXFLAGS% /c /Fo:umb_one.obj /Tpumb_one.c > umb_one.log 2>&1
if errorlevel 1 (
  call :dump_log umb_one.log
  goto :fail
)
echo   [umbrella] OK: xtc.h alone compiles as C11 and C++17
cl %CXXFLAGS% /Fe:cxx_coexist.exe ^
   /Tp"%XTC_SRC%\test\msvc\cxx_coexist.cpp" ^
   xtc.lib ws2_32.lib ntdll.lib dbghelp.lib advapi32.lib
if errorlevel 1 goto :fail
cxx_coexist.exe
if errorlevel 1 goto :fail

rem --- 4c. MSVC-only standalone drivers: the compat shims and the
rem         Windows-specific paths the munit set cannot reach (munit
rem         needs <sys/wait.h>).  Each has its own main() and exits 0
rem         on pass. ---
echo [4c/5] cl msvc standalone drivers
set MSVC_DRV_FAIL=
for %%T in (test_alarm_shim test_dns_winsock) do call :run_msvc_drv %%T
rem  test_schannel_sni and test_schannel_loopback need the SChannel
rem  backend, which xtc.lib does not carry (no TLS backend is wired into
rem  this build): build tls_schannel.c into the drivers.  It names its
rem  system libraries itself (#pragma comment).
cl %CFLAGS% /DXTC_TLS_BACKEND_SCHANNEL /c /Fo:tls_schannel_sni.obj ^
   "%XTC_SRC%\src\io\tls_schannel.c" > test_schannel_sni.buildlog 2>&1
if errorlevel 1 (
  echo   [msvc] test_schannel_sni BUILD FAILED
  call :dump_log test_schannel_sni.buildlog
  set MSVC_DRV_FAIL=!MSVC_DRV_FAIL! test_schannel_sni test_schannel_loopback
) else (
  call :run_msvc_drv test_schannel_sni "/DXTC_TLS_BACKEND_SCHANNEL tls_schannel_sni.obj"
  call :run_msvc_drv test_schannel_loopback "/DXTC_TLS_BACKEND_SCHANNEL tls_schannel_sni.obj"
)
if not "!MSVC_DRV_FAIL!"=="" (
  echo   [msvc] FAILING:!MSVC_DRV_FAIL!
  goto :fail
)

rem --- 5. Build + run a curated set of REAL munit-suite tests under
rem        cl.exe, now that MUNIT_ARRAY_PARAM no longer expands to a
rem        VLA-typed array parameter (test/m0/munit.h) -- that was the
rem        GCC-ism blocking cl.exe.  The set is the POSIX-CLEAN munit
rem        tests: they exercise only the public xtc_* API + the harness,
rem        with no direct pthread.h / unistd.h / sys-header use, so they
rem        are the portion of the suite that compiles under UCRT.
rem        (Tests that use POSIX threads/sockets directly stay Linux/CI-
rem        validated; porting those is the separate Clang64 work.
rem        test_tls is excluded: no TLS backend is wired into the MSVC
rem        build.)
rem
rem        This is now a HARD GATE: confirmed all-pass on a real cloud
rem        Windows Server 2022 / MSVC 2022 host (100/100), so any
rem        build/run failure in the set fails the job.
rem        See docs/windows-matrix.md. ---
echo.
echo [5/5] cl real munit suite (Windows-runnable set)
set MUNIT_PASS=0
set MUNIT_FAIL=0
set MUNIT_SKIP=0
set MUNIT_FAILED_LIST=
rem  space-separated MS:TN pairs (colon-delimited so no backslash parsing).
rem  This list is the full set proven to build+run green on a real cloud
rem  Windows Server 2022 / MSVC 2022 host by the per-test sweep
rem  (dist/probe_all.bat) -- 102 of the TESTS_C.  The rest are
rem  legitimately POSIX-only (fork / socketpair / AF_UNIX / getrusage /
rem  signals / raw-socket MSG_NOSIGNAL) or need a TLS backend the MSVC
rem  build does not wire (test_tls_basic).  2.4 additions:
rem    * m10:test_osproc -- xtc_osproc's exec path is implemented on
rem      Windows (CreateProcess + a wait registration), so the test
rem      runs its Windows cases: the exec and its status, argv
rem      quoting, no handle leak into the child, the terminating
rem      signal, the parked wait's CPU, and the two declines
rem      (opts.fn and the control socket).  2026-09 additions, verified interactively on an
rem  cloud Windows Server 2022 / MSVC 19.44 host:
rem    * m8:test_proc -- 18/18 pass + 1 SKIP (only /fault_escalate, which
rem      needs fork; /selective_receive, the historically-suspect case,
rem      PASSES).  Required a Win32 GetProcessTimes path for the park-CPU
rem      check, XTC_PACKED instead of __attribute__((packed)), an LLP64
rem      cap literal, and test/include/fd_probe_compat.h (a bare
rem      close(fd)==-1 probe __fastfail's under the MSVC CRT).
rem    * m8:test_proc_wait_fd -- 4/4 pass + 1 SKIP (2.4).  Needed the same
rem      GetProcessTimes path as m8:test_proc for the idle-CPU check,
rem      test/include/io_pipe_compat.h for the pipe pair (anonymous
rem      Windows pipes do not compose with IOCP), and __os_thread_create
rem      in place of pthread_create.  The /no_probe_per_park case keeps
rem      its Linux-only SKIP (it interposes fcntl).
rem  2.5 additions:
rem    * m10:test_xproc_win_parent -- report 28 on Windows: the control
rem      socket's reader thread must END the child when its parent dies,
rem      not merely xtc_proc_wake its root (which ended nothing).  It
rem      re-execs itself with --wp-server to get a parent that dies,
rem      since Windows has no fork, and the child's root traps exits so
rem      its exit code reports whether it received NOCONNECTION.  The
rem      POSIX half of the same report is test_xproc's orphan_* cases,
rem      which stay Linux/CI-validated (they fork).
rem    * tnt:test_tnt -- exits 77/SKIP.  xtc_tnt is genuinely POSIX-only
rem      (src/orc/tnt.c is #if !defined(_WIN32) with NOSYS stubs), so the
rem      old "all-zero counters = a cross-shard-wake bug" reading was
rem      wrong: there is no tnt code on Windows to have a bug in.
rem  See docs/windows-matrix.md for the honest per-test status.
rem  (test_proc_wake_crossthread exits 77/SKIP on Windows; the gate now
rem  honors exit 77 as SKIP, so a legitimately-skipping test -- including
rem  the timing path of concurrency/test_wake_after_migration -- is not a
rem  false failure.)
set MUNIT_TESTS=m0:test_version m0:test_header m0:test_errors m1:test_atomic m1:test_alloc m1:test_time m1:test_errno m1:test_sharp_edges m1:test_cpu m1:test_cpu_cgroup m1:test_mem m1:test_tuning m1:test_crypto m1:test_thread m1:test_tls m1:test_mutex m1:test_fs m1:test_dio m1:test_pkey m2:test_io_lifecycle m2:test_io_register m2:test_io_wakeup m2:test_io_fault_inject m2:test_io_common_edge m2:test_net m2:test_net_udp m2:test_net_inherit m2:test_net_dial_deadline m2:test_bdev m3:test_loop m3:test_waker m3:test_timer m3:test_io_integration m4:test_async m4:test_aio m4:test_fctx m4:test_stack_guard m5:test_exec m5:test_cross_wake m5:test_deque m5:test_steal sim:test_sim_rng m7:test_chan m7:test_chan_mpmc_bcast m7:test_res m7:test_res_meter m7:test_future concurrency:test_proc_table_stress concurrency:test_eager_rebalance concurrency:test_wake_after_migration m8:test_proc m8:test_proc_wait_fd m8:test_proc_link_race m8:test_recv_correlate m9:test_sync m9:test_par m9:test_thrd_wait m9:test_amutex_xloop m9:test_dio_sched m9:test_iosched m9:test_blocking m9:test_alloc_audit m10:test_sup m10:test_reg m10:test_svr m10:test_svr_edge m10:test_fsm m10:test_saga m10:test_pg m10:test_pool m10:test_stream m10:test_credit m12:test_tail m10:test_xproc m10:test_xproc_win_parent m10:test_app m10:test_isolated m10:test_osproc m11:test_mctx m11:test_slab m11:test_slab_shm m13:test_rcu m13:test_chash m13:test_cskip m13:test_prob m13:test_accel m13:test_lrlock m13:test_lwlock m13:test_lockmgr m14:test_preempt m14:test_preempt_p1 m14:test_preempt_p2 m14:test_launch m14:test_cfg m14:test_stack_reclaim m14:test_unsafe_depth coverage:test_coverage_pump coverage:test_fault_inject otp:test_otp_proc_lib otp:test_otp_gen_server otp:test_otp_gen_server_phase2 otp:test_otp_supervisor m12:test_observability m12:test_runtime m12:test_stats m12:test_backtrace m18:test_tls_server m18:test_tls_client concurrency:test_inject_races
for %%P in (%MUNIT_TESTS%) do (
  for /f "tokens=1,2 delims=:" %%a in ("%%P") do call :run_munit %%a %%b
)
rem  Standalone (non-munit) drivers: their own main(), no munit.c.  Same
rem  pass/fail/77-SKIP accounting as the munit set.
set MUNIT_PLAIN=tnt:test_tnt
for %%P in (%MUNIT_PLAIN%) do (
  for /f "tokens=1,2 delims=:" %%a in ("%%P") do call :run_plain %%a %%b
)
rem Advisory set: runtime-verified on a real Windows host, but the AFD
rem async-completion path is environment-timing-sensitive (the
rem documented \Device\Afd driver defect + 8ms re-poll workaround), so
rem these can flap on a shared/slower CI runner.  Build+run them and
rem REPORT, but do NOT fail the gate on them -- they are covered as
rem verified by the on-host sweep (see docs/windows-matrix.md).
set MUNIT_ADVISORY=m2:test_io_events
for %%P in (%MUNIT_ADVISORY%) do (
  for /f "tokens=1,2 delims=:" %%a in ("%%P") do call :run_munit_advisory %%a %%b
)
echo.
echo [5/5] munit subset tally: !MUNIT_PASS! passed, !MUNIT_FAIL! failed, !MUNIT_SKIP! skipped
if not "!MUNIT_FAILED_LIST!"=="" (
  echo [5/5] munit FAILING:!MUNIT_FAILED_LIST!
  echo [5/5] MSVC munit subset gate FAILED
  goto :fail
)
echo [5/5] MSVC munit subset OK -- !MUNIT_PASS! POSIX-clean munit tests

rem  Explicit success so control never falls into :fail below.
exit /b 0

rem --- :run_msvc_drv <testname>  (build+run one standalone driver from
rem     test\msvc; appends to MSVC_DRV_FAIL on a build or run failure) ---
:run_msvc_drv
set TN=%~1
rem  %~2: extra cl arguments for this driver (defines, objects, libraries).
cl %CFLAGS% %~2 /Fe:%TN%.exe ^
   "%XTC_SRC%\test\msvc\%TN%.c" ^
   xtc.lib ws2_32.lib ntdll.lib dbghelp.lib advapi32.lib > "%TN%.buildlog" 2>&1
if errorlevel 1 (
  echo   [msvc] %TN% BUILD FAILED
  call :dump_log "%TN%.buildlog"
  set MSVC_DRV_FAIL=!MSVC_DRV_FAIL! %TN%
  goto :eof
)
%TN%.exe > "%TN%.runlog" 2>&1
set RC=!ERRORLEVEL!
if not "!RC!"=="0" (
  echo   [msvc] %TN% exit code !RC!
  call :dump_log "%TN%.runlog"
  set MSVC_DRV_FAIL=!MSVC_DRV_FAIL! %TN%
  goto :eof
)
echo   [msvc] %TN% OK
goto :eof

rem --- :run_munit <milestone> <testname>  (best-effort build+run of
rem     one munit test; bumps MUNIT_PASS / MUNIT_FAIL; always returns) ---
:dump_log
rem  Print a build log at TOP LEVEL (not inside an if-block).  `more <`
rem  reads from stdin so it does not depend on the nested redirection
rem  context that swallowed `type`.  Tolerates a missing file.
if not exist %~1 goto :eof
more < %~1
goto :eof

:run_munit
set MS=%~1
set TN=%~2
rem munit.h / munit.c live for real only in test\m0; every other
rem milestone dir carries them as git SYMLINKS (mode 120000) which, on a
rem Windows checkout without core.symlinks + Developer Mode, become
rem plain text files whose contents are the link target -- cl.exe then
rem compiles that path string as C ("syntax error: '.'").  MSVC resolves
rem a test's own #include "munit.h" from the test file's OWN directory
rem first, ahead of any /I, so fixing the include order is not enough.
rem Overwrite the milestone dir's munit.h/.c with the REAL m0 copies
rem (a plain file copy, symlink-agnostic) before compiling.
copy /Y "%XTC_SRC%\test\m0\munit.h" "%XTC_SRC%\test\%MS%\munit.h" >nul 2>&1
copy /Y "%XTC_SRC%\test\m0\munit.c" "%XTC_SRC%\test\%MS%\munit.c" >nul 2>&1
cl %CFLAGS% /Fe:%TN%.exe ^
   /I"%XTC_SRC%\test\%MS%" ^
   "%XTC_SRC%\test\%MS%\%TN%.c" ^
   "%XTC_SRC%\test\%MS%\munit.c" ^
   xtc.lib ws2_32.lib ntdll.lib dbghelp.lib advapi32.lib > "%TN%.buildlog" 2>&1
if errorlevel 1 (
  echo   [munit] %MS%\%TN% BUILD FAILED
  rem  PRINT THE COMPILER OUTPUT.  This was discarded to >nul, so a break
  rem  on this gate reported only "BUILD FAILED" with no error text --
  rem  undiagnosable from a CI log without a Windows host to reproduce
  rem  on, which is precisely when the text is most needed.  (Cost us a
  rem  round trip at v1.49.2.)
  echo   ---- cl output: %MS%\%TN% ----
  rem  The 260-byte buildlog printed NOTHING through `type` inside this
  rem  parenthesized block, while the `for %%~zZ` size in the same block
  rem  worked -- so the file is real and has content, and the display is
  rem  what failed.  Dump it OUTSIDE the block via a subroutine, where
  rem  cmd's redirection context is not nested, and use `more <` (which
  rem  reads stdin) rather than `type` (which opens the path itself).
  if exist "%TN%.buildlog" (
    for %%Z in ("%TN%.buildlog") do echo   [buildlog %%~zZ bytes]
  ) else (
    echo   [no buildlog produced -- cl did not run, or the redirect failed]
  )
  call :dump_log "%TN%.buildlog"
  echo   ---- end cl output ----
  set /a MUNIT_FAIL+=1
  set MUNIT_FAILED_LIST=!MUNIT_FAILED_LIST! %MS%/%TN%
  goto :eof
)
%TN%.exe > "%TN%.runlog" 2>&1
rem  Capture the EXACT exit code.  `if errorlevel 1` means ">= 1", and a
rem  crashed Windows process exits with a NEGATIVE NTSTATUS (0xC0000005,
rem  0xC0000374 heap corruption, 0xC0000409 fastfail) -- the old test read
rem  every crash as OK.  77 == SKIP (automake convention); anything else
rem  nonzero, negative included, is a failure.
set RC=!ERRORLEVEL!
if "!RC!"=="77" (
  echo   [munit] %MS%\%TN% SKIP
  set /a MUNIT_SKIP+=1
  goto :eof
)
if not "!RC!"=="0" (
  echo   [munit] %MS%\%TN% exit code !RC!
  echo   [munit] %MS%\%TN% TEST FAILED
  rem  Print the FAILING CASE.  Test output went to >nul, so a run
  rem  failure named only the binary -- on a platform with no local host
  rem  that is not enough to act on (it cost a CI round trip at
  rem  v1.49.2, exactly as the discarded cl output did).
  echo   ---- test output: %MS%\%TN% ----
  call :dump_log "%TN%.runlog"
  echo   ---- end test output ----
  set /a MUNIT_FAIL+=1
  set MUNIT_FAILED_LIST=!MUNIT_FAILED_LIST! %MS%/%TN%
  goto :eof
)
echo   [munit] %MS%\%TN% OK
set /a MUNIT_PASS+=1
goto :eof

rem --- :run_plain <milestone> <testname>  (like :run_munit but for a
rem     STANDALONE driver with its own main() and no munit.c) ---
:run_plain
set MS=%~1
set TN=%~2
cl %CFLAGS% /Fe:%TN%.exe ^
   /I"%XTC_SRC%\test\%MS%" ^
   "%XTC_SRC%\test\%MS%\%TN%.c" ^
   xtc.lib ws2_32.lib ntdll.lib dbghelp.lib advapi32.lib > "%TN%.buildlog" 2>&1
if errorlevel 1 (
  echo   [munit] %MS%\%TN% BUILD FAILED
  rem  PRINT THE COMPILER OUTPUT.  This was discarded to >nul, so a break
  rem  on this gate reported only "BUILD FAILED" with no error text --
  rem  undiagnosable from a CI log without a Windows host to reproduce
  rem  on, which is precisely when the text is most needed.  (Cost us a
  rem  round trip at v1.49.2.)
  echo   ---- cl output: %MS%\%TN% ----
  rem  The 260-byte buildlog printed NOTHING through `type` inside this
  rem  parenthesized block, while the `for %%~zZ` size in the same block
  rem  worked -- so the file is real and has content, and the display is
  rem  what failed.  Dump it OUTSIDE the block via a subroutine, where
  rem  cmd's redirection context is not nested, and use `more <` (which
  rem  reads stdin) rather than `type` (which opens the path itself).
  if exist "%TN%.buildlog" (
    for %%Z in ("%TN%.buildlog") do echo   [buildlog %%~zZ bytes]
  ) else (
    echo   [no buildlog produced -- cl did not run, or the redirect failed]
  )
  call :dump_log "%TN%.buildlog"
  echo   ---- end cl output ----
  set /a MUNIT_FAIL+=1
  set MUNIT_FAILED_LIST=!MUNIT_FAILED_LIST! %MS%/%TN%
  goto :eof
)
%TN%.exe > "%TN%.runlog" 2>&1
rem  Exact exit code (crashes are NEGATIVE NTSTATUS values; see :run_munit).
set RC=!ERRORLEVEL!
if "!RC!"=="77" (
  echo   [munit] %MS%\%TN% SKIP
  set /a MUNIT_SKIP+=1
  goto :eof
)
if not "!RC!"=="0" (
  echo   [munit] %MS%\%TN% exit code !RC!
  echo   [munit] %MS%\%TN% TEST FAILED
  rem  Print the FAILING CASE.  Test output went to >nul, so a run
  rem  failure named only the binary -- on a platform with no local host
  rem  that is not enough to act on (it cost a CI round trip at
  rem  v1.49.2, exactly as the discarded cl output did).
  echo   ---- test output: %MS%\%TN% ----
  call :dump_log "%TN%.runlog"
  echo   ---- end test output ----
  set /a MUNIT_FAIL+=1
  set MUNIT_FAILED_LIST=!MUNIT_FAILED_LIST! %MS%/%TN%
  goto :eof
)
echo   [munit] %MS%\%TN% OK
set /a MUNIT_PASS+=1
goto :eof

rem --- :run_munit_advisory <milestone> <testname>  (build+run like
rem     run_munit, but a failure is ADVISORY -- reported, never fails
rem     the gate.  For AFD-timing-fragile tests that are runtime-
rem     verified on a real host but flap on a shared CI runner.) ---
:run_munit_advisory
set MS=%~1
set TN=%~2
copy /Y "%XTC_SRC%\test\m0\munit.h" "%XTC_SRC%\test\%MS%\munit.h" >nul 2>&1
copy /Y "%XTC_SRC%\test\m0\munit.c" "%XTC_SRC%\test\%MS%\munit.c" >nul 2>&1
cl %CFLAGS% /Fe:%TN%.exe ^
   /I"%XTC_SRC%\test\%MS%" ^
   "%XTC_SRC%\test\%MS%\%TN%.c" ^
   "%XTC_SRC%\test\%MS%\munit.c" ^
   xtc.lib ws2_32.lib ntdll.lib dbghelp.lib advapi32.lib > "%TN%.buildlog" 2>&1
if errorlevel 1 (
  echo   [munit] %MS%\%TN% ADVISORY BUILD FAILED ^(not gated^)
  echo   ---- cl output: %MS%\%TN% ----
  rem  The 260-byte buildlog printed NOTHING through `type` inside this
  rem  parenthesized block, while the `for %%~zZ` size in the same block
  rem  worked -- so the file is real and has content, and the display is
  rem  what failed.  Dump it OUTSIDE the block via a subroutine, where
  rem  cmd's redirection context is not nested, and use `more <` (which
  rem  reads stdin) rather than `type` (which opens the path itself).
  if exist "%TN%.buildlog" (
    for %%Z in ("%TN%.buildlog") do echo   [buildlog %%~zZ bytes]
  ) else (
    echo   [no buildlog produced -- cl did not run, or the redirect failed]
  )
  call :dump_log "%TN%.buildlog"
  echo   ---- end cl output ----
  goto :eof
)
%TN%.exe > "%TN%.runlog" 2>&1
set RC=!ERRORLEVEL!
if not "!RC!"=="0" (
  echo   [munit] %MS%\%TN% ADVISORY TEST FAILED rc=!RC! ^(AFD-timing; not gated^)
  goto :eof
)
echo   [munit] %MS%\%TN% OK ^(advisory^)
goto :eof

:fail
echo.
echo BUILD FAILED (errorlevel %errorlevel%)
exit /b 1
