@echo off
setlocal
rem Incremental orchestration lives in scripts\build-incremental.ps1
rem (objects cached by scripts\build-objects.ps1; links/resources/identity/
rem setup rebuilt only when their inputs changed).
set "MODE=full"
if /I "%~1"=="skip-tests" set "MODE=skip-tests"
if /I "%~1"=="clean-objects" set "MODE=clean-objects"
pwsh -NoProfile -ExecutionPolicy Bypass -File "%~dp0build-incremental.ps1" -Mode %MODE%
if errorlevel 1 exit /b 1
exit /b 0
