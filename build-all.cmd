@echo off
rem Builds the 64-bit, the 32-bit and the ARM version into dist\. The last one needs the ARM64 build tools of Visual Studio;
rem without them it is left out, unless asked for with: build-all arm64
setlocal
cd /d "%~dp0"
if not exist dist mkdir dist || exit /b 1
call :one x64 x64 || exit /b 1
call :one x86 Win32 || exit /b 1
echo Built dist\dirk-x64.exe and dist\dirk-x86.exe
if /i "%~1"=="arm64" goto arm
for /f "usebackq delims=" %%v in (`"%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.ARM64 -property installationPath`) do goto arm
echo Left out the ARM version: the ARM64 build tools are not installed
exit /b 0

:arm
call :one arm64 ARM64 || exit /b 1
echo Built dist\dirk-arm64.exe
exit /b 0

:one
cmake -S . -B build\%1 -A %2 >nul && cmake --build build\%1 --config Release -- -m -v:m -nologo && copy /y build\%1\Release\dirk.exe dist\dirk-%1.exe >nul
exit /b %errorlevel%
