@echo off
setlocal
cd /d "%~dp0"
test_harness.exe
exit /b %ERRORLEVEL%
