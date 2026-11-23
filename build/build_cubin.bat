@echo off
rem Thin wrapper kept for the documented command; build_cubin.ps1 does the work
rem and accepts -CudaRoot / -CudaArch / -MsvcRoot / -SdkRoot / -SdkVersion.
setlocal
set "PS=pwsh"
where pwsh >nul 2>nul || set "PS=powershell"
"%PS%" -NoProfile -ExecutionPolicy Bypass -File "%~dp0build_cubin.ps1" %*
exit /b %errorlevel%
