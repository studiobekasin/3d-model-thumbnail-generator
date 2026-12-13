@echo off
rem 3D Model Thumbnail Generator - install 3D thumbnails (STL, OBJ, STEP/STP, FBX, FPX) and reset the icon cache.
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%~dp0install.ps1" %* & pause & exit /b
