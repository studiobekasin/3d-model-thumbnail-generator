@echo off
rem Puts every desktop icon back where SaveDesktopLayout.cmd / ResetIconCache.cmd last saved it.
"%SystemRoot%\System32\WindowsPowerShell\v1.0\powershell.exe" -NoProfile -ExecutionPolicy Bypass -File "%~dp0desktop-layout.ps1" -Restore & pause & exit /b
