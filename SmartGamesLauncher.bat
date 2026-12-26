@echo off
setlocal
if not exist "%~dp0SmartGamesLauncher.exe" (
    powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%~dp0build_launcher.ps1" -OutExe "%~dp0SmartGamesLauncher.exe"
    if errorlevel 1 pause & exit /b 1
)
start "" "%~dp0SmartGamesLauncher.exe" %*
