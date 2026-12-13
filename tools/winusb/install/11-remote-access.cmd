@echo off
rem Remote access from the development PC: SSH with one key, no passwords, local network only. Undo: undo-remote-access.cmd
net session >nul 2>&1
if errorlevel 1 (powershell -NoProfile -Command "Start-Process -Verb RunAs -FilePath '%~f0'" & exit /b)
cd /d "%~dp0"
set L=C:\spes\install.log
echo ==== %date% %time% %~nx0 >> %L%
powershell -NoProfile -ExecutionPolicy Bypass -File winboot\ssh\setup.ps1 > C:\spes\ssh-setup.log 2>&1
type C:\spes\ssh-setup.log
echo This window closes by itself.
timeout /t 30 /nobreak >nul
