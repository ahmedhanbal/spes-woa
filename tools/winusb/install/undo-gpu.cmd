@echo off
rem Back to the plain display. Use it from "Windows without GPU" in the UEFI menu if the screen stays black.
net session >nul 2>&1
if errorlevel 1 (powershell -NoProfile -Command "Start-Process -Verb RunAs -FilePath '%~f0'" & exit /b)
cd /d "%~dp0"
set L=C:\spes\install.log
echo ==== %date% %time% %~nx0 >> %L%
del C:\spes\umd.enable 2>nul
echo guard> C:\spes\gpuw.guard
echo GPU drawing is off and the GPU driver will not start any more. Shut down and start again with Continue.
echo To try again: run 2-gpu-driver.
echo This window closes by itself.
timeout /t 30 /nobreak >nul
