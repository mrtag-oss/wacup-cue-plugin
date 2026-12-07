@echo off
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0install_midi.ps1" %*
pause
