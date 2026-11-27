@echo off
rem 一键 Release 构建（等价于 powershell -ExecutionPolicy Bypass -File build.ps1）
setlocal
pushd "%~dp0"
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0build.ps1" -Config release %*
set RC=%ERRORLEVEL%
popd
exit /b %RC%
