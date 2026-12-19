@echo off
rem Double-click: checks this PC and your phone, builds iOS for it, and asks before each step that writes to the phone.
title ios-hyper
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%~dp0ios-hyper.ps1" %*
echo.
pause
