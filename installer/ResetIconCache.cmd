@echo off
rem Wipes Explorer's thumbnail + icon caches and restarts Explorer (open folder windows will close).
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%~dp0reset-icon-cache.ps1" & pause & exit /b
