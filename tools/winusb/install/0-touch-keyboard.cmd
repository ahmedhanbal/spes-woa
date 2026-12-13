@echo off
rem touch keyboard: always show its taskbar button, and open it when a text field is tapped without a real keyboard
reg add "HKCU\Software\Microsoft\TabletTip\1.7" /v TipbandDesiredVisibility /t REG_DWORD /d 1 /f >nul
reg add "HKCU\Software\Microsoft\TabletTip\1.7" /v EnableDesktopModeAutoInvoke /t REG_DWORD /d 1 /f >nul
taskkill /f /im explorer.exe >nul 2>&1
start explorer.exe
