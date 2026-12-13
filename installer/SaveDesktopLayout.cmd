@echo off
rem Saves the current position of every desktop icon (restore later with RestoreDesktopLayout.cmd).
"%SystemRoot%\System32\WindowsPowerShell\v1.0\powershell.exe" -NoProfile -ExecutionPolicy Bypass -File "%~dp0desktop-layout.ps1" -Save & pause & exit /b
