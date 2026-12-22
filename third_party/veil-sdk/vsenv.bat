@echo off
rem Sets up the 64-bit MSVC compiler for the build scripts. Nothing to do when cl.exe already works
rem (a "x64 Native Tools Command Prompt"); otherwise Visual Studio is found with vswhere, any edition
rem from 2022 on (Community is free). Needs the "Desktop development with C++" workload.
where cl >nul 2>nul && exit /b 0
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if not exist "%VSWHERE%" goto none
set "VSDIR="
for /f "usebackq delims=" %%i in (`"%VSWHERE%" -latest -prerelease -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VSDIR=%%i"
if not defined VSDIR goto none
call "%VSDIR%\VC\Auxiliary\Build\vcvars64.bat" >nul
where cl >nul 2>nul && exit /b 0
:none
echo Visual Studio with C++ was not found. Install Visual Studio 2022 or newer (Community is free) with the
echo "Desktop development with C++" workload, or run this from an "x64 Native Tools Command Prompt".
exit /b 1
