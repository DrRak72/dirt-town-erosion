@echo off
setlocal
"%CUDA_PATH%\bin\nvcc.exe" -O3 -arch=sm_86 --fmad=false --ftz=true -std=c++17 -Xcompiler=/MT -c "%~dp0src\gpu.cu" -o "%~1"
exit /b %errorlevel%
