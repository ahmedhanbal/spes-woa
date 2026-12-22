@echo off
rem Brings back the graphics files, settings and drivers from before 13-graphics.cmd. Restart afterwards.
net session >nul 2>&1
if errorlevel 1 (powershell -NoProfile -Command "Start-Process -Verb RunAs -FilePath '%~f0'" & exit /b)
cd /d "%~dp0"
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0graphics.ps1" -Undo
timeout /t 30 /nobreak >nul
