@echo off
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%~dp0install_wma.ps1" %*
pause
