@echo off
setlocal
set "OUT=%~1"
for %%K in (start momentum friction budget flux diagonal update) do (
    fxc /nologo /O3 /Gis /T cs_5_0 /E %%K /Vn cs_%%K /Fh "%OUT%\cs_%%K.h" "%~dp0src\flow.hlsl" || exit /b 1
)
(for %%K in (start momentum friction budget flux diagonal update) do echo #include "cs_%%K.h") > "%OUT%\flow_shaders.h"
cl /nologo /O2 /std:c++20 /MT /EHa /W4 /arch:AVX2 /I"%OUT%" /c "%~dp0src\direct.cpp" /Fo"%OUT%\direct.obj"
exit /b %errorlevel%
