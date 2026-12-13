@echo off
rem 3D Model Thumbnail Generator - remove and restore previous thumbnail handlers.
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%~dp0uninstall.ps1" %* & pause & exit /b
