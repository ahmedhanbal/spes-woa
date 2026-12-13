@echo off
rem Removes the SSH server, its key and its firewall rule
net session >nul 2>&1
if errorlevel 1 (powershell -NoProfile -Command "Start-Process -Verb RunAs -FilePath '%~f0'" & exit /b)
cd /d "%~dp0"
set L=C:\spes\install.log
echo ==== %date% %time% %~nx0 >> %L%
powershell -NoProfile -ExecutionPolicy Bypass -File winboot\ssh\remove.ps1
timeout /t 20 /nobreak >nul
