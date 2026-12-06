@echo off
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0install_x64_loader.ps1" %*
pause
