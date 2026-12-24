@echo off
rem cuda.bat SOURCE OUTPUT
setlocal
"%CUDA_PATH%\bin\nvcc.exe" -O3 -arch=sm_86 --fmad=false --ftz=true -std=c++17 -Xcompiler=/MT -c "%~1" -o "%~2"
exit /b %errorlevel%
