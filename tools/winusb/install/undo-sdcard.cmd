@echo off
rem Removes the microSD card driver. SpesRpm stays: its card power does no harm without the driver.
net session >nul 2>&1
if errorlevel 1 (powershell -NoProfile -Command "Start-Process -Verb RunAs -FilePath '%~f0'" & exit /b)
cd /d "%~dp0"
SpesSd-arm64\devcon.exe remove Root\SpesSd
timeout /t 10 /nobreak >nul
