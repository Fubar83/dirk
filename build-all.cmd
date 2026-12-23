@echo off
rem Builds the 64-bit and the 32-bit version into dist\.
setlocal
cd /d "%~dp0"
if not exist dist mkdir dist || exit /b 1
call :one x64 x64 || exit /b 1
call :one x86 Win32 || exit /b 1
echo Built dist\flint-x64.exe and dist\flint-x86.exe
exit /b 0

:one
cmake -S . -B build\%1 -A %2 >nul && cmake --build build\%1 --config Release -- -m -v:m -nologo && copy /y build\%1\Release\flint_demo.exe dist\flint-%1.exe >nul
exit /b %errorlevel%
