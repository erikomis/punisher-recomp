@echo off
rem The Punisher for Windows: what RecompLauncher runs (recomplauncher.json).
rem   punisher.cmd --prepare --game (disc image or folder)   build it, once
rem   punisher.cmd --play    --game (disc image or folder)   play
rem scripts\windows\punisher.ps1 does the work; see the top of it.
setlocal
title punisher.cmd
"%SystemRoot%\System32\WindowsPowerShell\v1.0\powershell.exe" -NoLogo -NoProfile -NonInteractive -ExecutionPolicy Bypass -File "%~dp0scripts\windows\punisher.ps1" %*
exit /b %errorlevel%
