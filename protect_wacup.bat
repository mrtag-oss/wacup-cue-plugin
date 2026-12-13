@echo off
setlocal
set "SCRIPT=%~dp0protect_wacup.ps1"
if "%~1"=="" (
    powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%SCRIPT%"
    pause
    exit /b %ERRORLEVEL%
)
if /I "%~x1"==".exe" (
    powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%SCRIPT%" -Action SafeUpdate -InstallerPath "%~1"
    pause
    exit /b %ERRORLEVEL%
)
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%SCRIPT%" %*
pause
