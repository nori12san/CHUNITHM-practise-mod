@echo off
setlocal
cd /d "%~dp0.."

rem Build a test-only copy of the mod that accepts a simulated hotkey state,
rem then build the mock-target test harness.
if not defined ZIG set "ZIG=zig"
if not defined ZIG_GLOBAL_CACHE_DIR set "ZIG_GLOBAL_CACHE_DIR=%CD%\zig-cache-global"
if not defined ZIG_LOCAL_CACHE_DIR set "ZIG_LOCAL_CACHE_DIR=%CD%\zig-cache-local"

"%ZIG%" cc -target x86-windows-gnu -O2 -s -shared ^
  -DCHUSAN_RESTART_TEST -fno-stack-protector ^
  -I "vendor\minhook\include" -I "vendor\minhook\src" ^
  -o "tests\chusan_restart.dll" ^
  "src\chusan_restart.c" ^
  "vendor\minhook\src\hook.c" ^
  "vendor\minhook\src\buffer.c" ^
  "vendor\minhook\src\trampoline.c" ^
  "vendor\minhook\src\hde\hde32.c" ^
  -luser32
if errorlevel 1 exit /b 1

"%ZIG%" cc -target x86-windows-gnu -O0 ^
  -o "tests\test_harness.exe" ^
  "tests\test_harness.c" "tests\mock_targets.s" -luser32
if errorlevel 1 exit /b 1

copy /y "chusan_restart.ini" "tests\chusan_restart.ini" >nul
echo Built test harness and test DLL in tests\
