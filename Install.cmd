@echo off
rem LRC lyrics import - Audacity 4.0.2 one-click installer (current user only).
rem Double-click this file after extracting the offline ZIP. It only runs
rem Install.ps1 next to it with a Bypass for this process; no policy is changed.
setlocal DisableDelayedExpansion
title LRC Lyrics Import - Audacity 4.0.2 Install
set "PS_EXE=%SystemRoot%\System32\WindowsPowerShell\v1.0\powershell.exe"
if not exist "%PS_EXE%" (
    echo [ERROR] Windows PowerShell 5.1 was not found: "%PS_EXE%"
    echo Nothing was changed.
    pause
    exit /b 1
)
if not exist "%~dp0Install.ps1" (
    echo [ERROR] Install.ps1 was not found next to this file: "%~dp0Install.ps1"
    echo Nothing was changed.
    pause
    exit /b 1
)
if /i "%~1"=="--test" goto isolated
"%PS_EXE%" -NoLogo -NoProfile -NonInteractive -ExecutionPolicy Bypass -File "%~dp0Install.ps1"
set "RC=%ERRORLEVEL%"
echo.
if not "%RC%"=="0" (
    echo [ERROR] Installation failed with exit code %RC%. See the messages above.
) else (
    echo [OK] Installation finished. You can close this window.
)
pause
exit /b %RC%

:isolated
if "%~2"=="" exit /b 2
"%PS_EXE%" -NoLogo -NoProfile -NonInteractive -File "%~dp0Install.ps1" -TestRoot "%~2"
exit /b %ERRORLEVEL%
