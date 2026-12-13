@echo off
rem Windows updates on again. Do not install 24H2 or later, it does not start on this phone.
net session >nul 2>&1
if errorlevel 1 (powershell -NoProfile -Command "Start-Process -Verb RunAs -FilePath '%~f0'" & exit /b)
cd /d "%~dp0"
set L=C:\spes\install.log
echo ==== %date% %time% %~nx0 >> %L%
reg delete "HKLM\SOFTWARE\Policies\Microsoft\Windows\WindowsUpdate" /f >> %L% 2>&1
echo Updates are allowed again.
timeout /t 10 /nobreak >nul
