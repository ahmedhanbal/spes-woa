@echo off
rem Direct3D 11, OpenGL, Vulkan and video decoding on the Adreno 610 for all apps, and the drivers with the shutdown fixes.
rem Needs the folders files and drivers next to this script. Restart afterwards. Undo: undo-graphics.cmd
net session >nul 2>&1
if errorlevel 1 (powershell -NoProfile -Command "Start-Process -Verb RunAs -FilePath '%~f0'" & exit /b)
cd /d "%~dp0"
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0graphics.ps1"
timeout /t 30 /nobreak >nul
