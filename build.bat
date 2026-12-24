@echo off
rem build.bat                 builds mod\rak_erosion.dll
rem build.bat test            builds it and runs every test affected since its last pass
rem build.bat NAME            builds and runs one test, such as transport
rem build.bat compare [...]   times CUDA against DirectCompute
setlocal
call "%~dp0env.bat" || exit /b 1
cd /d "%~dp0"
for %%T in (ninja.exe) do if "%%~$PATH:T"=="" (
    echo Ninja was not found. In the Visual Studio Installer, add "C++ CMake tools for Windows".
    exit /b 1
)
if not exist build mkdir build
set "GPU="
set "LIBS="
set "DEFINES="
set "TESTS="
if not defined EROSION_CPU (
    set "GPU=build\direct.obj"
    set "LIBS=d3d11.lib"
    set "DEFINES=/DRAK_EROSION_GPU"
    set "TESTS=build\gpu.ok"
)
if defined GPU if exist "%CUDA_PATH%\bin\nvcc.exe" if not defined EROSION_DIRECT_ONLY (
    set "GPU=%GPU% build\flow_cuda.obj build\lapse_cuda.obj"
    set "LIBS=%LIBS% "%CUDA_PATH%\lib\x64\cudart_static.lib""
    set "DEFINES=%DEFINES% /DRAK_EROSION_CUDA"
    set "TESTS=%TESTS% build\compare.ok build\lapse.ok build\site_lapse.ok"
)
rem A phony target needs an input, or Ninja treats it as always out of date.
> build\config.ninja (
    echo gpu = %GPU%
    echo libs = %LIBS%
    echo define_gpu = %DEFINES%
    echo build solvers: phony build.ninja %GPU%
    echo build gpu_tests: phony build.ninja %TESTS%
)
set /a JOBS=NUMBER_OF_PROCESSORS / 2 + 1
if /i "%~1"=="compare" goto compare
ninja -j %JOBS% %1
exit /b %errorlevel%

:compare
ninja -j %JOBS% build\compare.exe || exit /b 1
build\compare.exe %2 %3 %4
exit /b %errorlevel%
