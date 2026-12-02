@echo off
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0pvp_launcher.ps1" -TwoCopies -TestApi -Channel latest
