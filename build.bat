@echo off
setlocal
call "%~dp0third_party\veil-sdk\vsenv.bat" || exit /b 1
cd /d "%~dp0"
if not exist build mkdir build
set "FLAGS=/nologo /MT /EHa /std:c++20 /O2 /arch:AVX2 /Ithird_party\veil-sdk /Fobuild\"
if /i "%~1"=="soil" goto soil
set "COMPARE="
set "GPU="
set "CUDALIB="
if not defined EROSION_CPU (
    call "%~dp0direct.bat" build || exit /b 1
    set "GPU=/DRAK_EROSION_GPU build\direct.obj"
    set "CUDALIB=d3d11.lib"
)
if defined GPU if exist "%CUDA_PATH%\bin\nvcc.exe" if not defined EROSION_DIRECT_ONLY (
    call "%~dp0cuda.bat" build\flow_cuda.obj || exit /b 1
    set "GPU=%GPU% /DRAK_EROSION_CUDA build\flow_cuda.obj"
    set "CUDALIB=%CUDALIB% "%CUDA_PATH%\lib\x64\cudart_static.lib""
    set "COMPARE=1"
)
cl %FLAGS% /W4 /DNDEBUG src\rak_erosion.cpp %GPU% /LD /Fe:mod\rak_erosion.dll /link /IMPLIB:build\rak_erosion.lib user32.lib %CUDALIB% || exit /b 1
if /i "%~1"=="compare" goto compare
if /i not "%~1"=="test" exit /b 0
cl %FLAGS% /W4 tests\relief.cpp /Fe:build\relief.exe || exit /b 1
build\relief.exe || exit /b 1
cl %FLAGS% /W4 tests\native.cpp /Fe:build\native.exe /link user32.lib || exit /b 1
build\native.exe || exit /b 1
if defined GPU (
    cl %FLAGS% /W4 tests\gpu.cpp %GPU% /Fe:build\gpu.exe /link %CUDALIB% || exit /b 1
    build\gpu.exe || exit /b 1
    if defined COMPARE call :compare || exit /b 1
)
cl %FLAGS% /W4 tests\transport.cpp /Fe:build\transport.exe || exit /b 1
build\transport.exe || exit /b 1
cl %FLAGS% /W4 tests\eddies.cpp %GPU% /Fe:build\eddies.exe /link %CUDALIB% || exit /b 1
build\eddies.exe || exit /b 1
cl %FLAGS% /W4 tests\recycle.cpp /Fe:build\recycle.exe || exit /b 1
build\recycle.exe || exit /b 1
cl %FLAGS% /W4 tests\link.cpp /Fe:build\link.exe || exit /b 1
build\link.exe || exit /b 1
cl %FLAGS% /W4 tests\site.cpp /Fe:build\site.exe /link user32.lib || exit /b 1
build\site.exe || exit /b 1
:soil
cl %FLAGS% /W4 tests\soil.cpp /Fe:build\soil.exe || exit /b 1
build\soil.exe
exit /b %errorlevel%

:compare
if not defined COMPARE exit /b 1
cl %FLAGS% /W4 tests\compare.cpp %GPU% /Fe:build\compare.exe /link %CUDALIB% || exit /b 1
if /i "%~1"=="compare" shift
build\compare.exe %1 %2 %3
exit /b %errorlevel%
