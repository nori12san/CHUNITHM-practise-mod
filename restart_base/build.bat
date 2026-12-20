@echo off
setlocal
cd /d "%~dp0"

rem Build the 32-bit mod DLL with Zig's bundled clang/mingw-w64.
rem Set ZIG to a zig.exe path if zig is not on PATH.

if not defined ZIG set "ZIG=zig"
if not defined ZIG_GLOBAL_CACHE_DIR set "ZIG_GLOBAL_CACHE_DIR=%CD%\zig-cache-global"
if not defined ZIG_LOCAL_CACHE_DIR set "ZIG_LOCAL_CACHE_DIR=%CD%\zig-cache-local"

"%ZIG%" cc -target x86-windows-gnu -O2 -s -shared ^
  -fno-stack-protector ^
  -I "vendor\minhook\include" -I "vendor\minhook\src" ^
  -o "chusan_restart.dll" ^
  "src\chusan_restart.c" ^
  "vendor\minhook\src\hook.c" ^
  "vendor\minhook\src\buffer.c" ^
  "vendor\minhook\src\trampoline.c" ^
  "vendor\minhook\src\hde\hde32.c" ^
  -luser32

if errorlevel 1 (
  echo Build failed.
  exit /b 1
)
echo Built chusan_restart.dll
