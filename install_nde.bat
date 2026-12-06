@echo off
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0install_nde.ps1" %*
pause
