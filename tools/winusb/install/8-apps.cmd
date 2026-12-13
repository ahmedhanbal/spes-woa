@echo off
rem Microsoft Store, then Snipping Tool and Camera from it. Needs Wi-Fi.
net session >nul 2>&1
if errorlevel 1 (powershell -NoProfile -Command "Start-Process -Verb RunAs -FilePath '%~f0'" & exit /b)
cd /d "%~dp0"
set L=C:\spes\install.log
echo ==== %date% %time% %~nx0 >> %L%
powershell -NoProfile -ExecutionPolicy Bypass -File winboot\apps.ps1
echo This window closes by itself.
timeout /t 20 /nobreak >nul
