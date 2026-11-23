@echo off
rem vcvars64.bat in this VS install fails ("\Microsoft was unexpected"), so the
rem environment is assembled by hand: MSVC 14.51 + Windows SDK 10.0.26100.0.
set MSVC=C:\Program Files (x86)\Microsoft Visual Studio\18\BuildTools\VC\Tools\MSVC\14.51.36231
set SDK=C:\Program Files (x86)\Windows Kits\10
set VERSION=10.0.26100.0
set PATH=%MSVC%\bin\Hostx64\x64;%PATH%
set INCLUDE=%MSVC%\include;%SDK%\Include\%VERSION%\ucrt;%SDK%\Include\%VERSION%\um;%SDK%\Include\%VERSION%\shared;%SDK%\Include\%VERSION%\winrt
set LIB=%MSVC%\lib\x64;%SDK%\Lib\%VERSION%\ucrt\x64;%SDK%\Lib\%VERSION%\um\x64
"D:\ProgramFiles\CUDA\bin\nvcc.exe" -cubin --use-local-env -arch=sm_89 -O3 -ccbin "%MSVC%\bin\Hostx64\x64\cl.exe" "%~dp0..\cuda_probe\field_kernels.cu" -o "%~dp0..\cuda_probe\field_kernels.cubin"
if errorlevel 1 exit /b 1
echo CUBIN OK
