@echo off
rem Screenshot button on the taskbar; Start menu and desktop entries to restart into Android or OrangeFox
net session >nul 2>&1
if errorlevel 1 (powershell -NoProfile -Command "Start-Process -Verb RunAs -FilePath '%~f0'" & exit /b)
cd /d "%~dp0"
set L=C:\spes\install.log
echo ==== %date% %time% %~nx0 >> %L%
md C:\spes\bin 2>nul
copy /y winboot\*.* C:\spes\bin\ >> %L% 2>&1
powershell -NoProfile -ExecutionPolicy Bypass -File C:\spes\bin\shortcuts.ps1 >> %L% 2>&1
rem the layout policy adds the pin and keeps the existing ones
reg add "HKLM\SOFTWARE\Policies\Microsoft\Windows\Explorer" /v StartLayoutFile /t REG_EXPAND_SZ /d C:\spes\bin\taskbar.xml /f >> %L% 2>&1
reg add "HKLM\SOFTWARE\Policies\Microsoft\Windows\Explorer" /v LockedStartLayout /t REG_DWORD /d 1 /f >> %L% 2>&1
taskkill /f /im explorer.exe >nul 2>&1
start explorer.exe
echo Done. If the Screenshot button is not on the taskbar, sign out and in once.
timeout /t 15 /nobreak >nul
