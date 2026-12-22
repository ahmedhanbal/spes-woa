@echo off
rem Removes Spes Control and its two shortcuts. The settings made with it stay.
net session >nul 2>&1
if errorlevel 1 (powershell -NoProfile -Command "Start-Process -Verb RunAs -FilePath '%~f0'" & exit /b)
taskkill /im SpesControl.exe >nul 2>&1
timeout /t 1 /nobreak >nul
del "%SystemRoot%\System32\spes\SpesControl.exe"
del "%ProgramData%\Microsoft\Windows\Start Menu\Programs\Spes Control.lnk"
del "%PUBLIC%\Desktop\Spes Control.lnk"
echo Done.
timeout /t 10 /nobreak >nul
