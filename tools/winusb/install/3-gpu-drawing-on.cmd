@echo off
rem Let the desktop (dwm.exe only) draw with the GPU. Run after the GPU driver started fine at least once.
net session >nul 2>&1
if errorlevel 1 (powershell -NoProfile -Command "Start-Process -Verb RunAs -FilePath '%~f0'" & exit /b)
cd /d "%~dp0"
set L=C:\spes\install.log
echo ==== %date% %time% %~nx0 >> %L%
if not exist C:\SpesGpuW.log (echo Run step 2 first. & timeout /t 15 & exit /b)
echo on> C:\spes\umd.enable
echo on> C:\spes\umd.dwmonly
md C:\ProgramData\spes 2>nul
echo on> C:\ProgramData\spes\umd.log.enable
echo The GPU draws the desktop from the next start on. Turning off in 10 s.
shutdown /s /t 10
echo This window closes by itself.
timeout /t 30 /nobreak >nul
