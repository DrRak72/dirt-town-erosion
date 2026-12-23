@echo off
rem Sets up the 64-bit MSVC compiler. vcvars64.bat starts about a hundred small processes, which can
rem take a minute. Keep what it sets in build\msvc.bat until that compiler or Windows SDK is gone.
for %%T in (cl.exe) do if not "%%~$PATH:T"=="" exit /b 0
if exist "%~dp0build\msvc.bat" call "%~dp0build\msvc.bat"
for %%T in (cl.exe) do if not "%%~$PATH:T"=="" exit /b 0
call "%~dp0third_party\veil-sdk\vsenv.bat" || exit /b 1
setlocal enabledelayedexpansion
for %%T in (cl.exe fxc.exe ninja.exe) do set "DIR_%%~nT=%%~dp$PATH:T"
if not defined DIR_cl exit /b 0
if not defined DIR_fxc exit /b 0
if not defined DIR_ninja exit /b 0
if not exist "%~dp0build" mkdir "%~dp0build"
> "%~dp0build\msvc.bat" (
    echo @if not exist "!DIR_cl!cl.exe" exit /b
    echo @if not exist "!DIR_fxc!fxc.exe" exit /b
    echo @set "INCLUDE=!INCLUDE!"
    echo @set "LIB=!LIB!"
    echo @set "LIBPATH=!LIBPATH!"
    echo @set "PATH=!DIR_cl!;!DIR_fxc!;!DIR_ninja!;%%PATH%%"
)
endlocal
rem A stray quote in PATH hides the entries after it from cmd. Put the tools first.
call "%~dp0build\msvc.bat"
exit /b 0
