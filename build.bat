@echo off
setlocal
cd /d "%~dp0"

rem Build the 32-bit practice-mode mod DLL with Zig's bundled clang/mingw-w64.
rem Set ZIG to a zig.exe path if zig is not on PATH.

if not defined ZIG set "ZIG=zig"
if not defined ZIG_GLOBAL_CACHE_DIR set "ZIG_GLOBAL_CACHE_DIR=%CD%\zig-cache-global"
if not defined ZIG_LOCAL_CACHE_DIR set "ZIG_LOCAL_CACHE_DIR=%CD%\zig-cache-local"

"%ZIG%" cc -target x86-windows-gnu -O2 -s -shared ^
  -fno-stack-protector ^
  -I "restart_base\vendor\minhook\include" -I "restart_base\vendor\minhook\src" ^
  -o "chusan_practice.dll" ^
  "src\chusan_practice.c" ^
  "restart_base\vendor\minhook\src\hook.c" ^
  "restart_base\vendor\minhook\src\buffer.c" ^
  "restart_base\vendor\minhook\src\trampoline.c" ^
  "restart_base\vendor\minhook\src\hde\hde32.c" ^
  -luser32 -ld3d9

if errorlevel 1 (
  echo Build failed.
  exit /b 1
)
echo Built chusan_practice.dll
