@echo off
cd /d "%~dp0"
powershell -NoProfile -ExecutionPolicy Bypass -Command "& { Start-Transcript -Path (Join-Path $env:TEMP 'pvp_install_log.txt') -Force | Out-Null; & '%~dp0pvp_install.ps1'; Stop-Transcript | Out-Null }"
