@echo off
rem Runs before the main window (winpeshl.ini): settings only a new console picks up, then the driver.
rem Large font; QuickEdit off, or a tap on the console would pause it.
reg add HKCU\Console /v QuickEdit /t REG_DWORD /d 0 /f >nul
reg add HKCU\Console /v FaceName /t REG_SZ /d Consolas /f >nul
reg add HKCU\Console /v FontFamily /t REG_DWORD /d 0x36 /f >nul
reg add HKCU\Console /v FontSize /t REG_DWORD /d 0x001A0000 /f >nul
reg add HKCU\Console /v WindowSize /t REG_DWORD /d 0x00320048 /f >nul
reg add HKCU\Console /v ScreenBufferSize /t REG_DWORD /d 0x01F40048 /f >nul
rem on-screen keyboard: full width at the bottom of the 1080 x 2400 panel
reg add HKCU\Software\Microsoft\Osk /v WindowLeft /t REG_DWORD /d 0 /f >nul
reg add HKCU\Software\Microsoft\Osk /v WindowTop /t REG_DWORD /d 1650 /f >nul
reg add HKCU\Software\Microsoft\Osk /v WindowWidth /t REG_DWORD /d 1080 /f >nul
reg add HKCU\Software\Microsoft\Osk /v WindowHeight /t REG_DWORD /d 600 /f >nul
wpeinit
rem the driver logs to C:\SpesTouch.log; PE runs from X: and has no C:
md X:\spes\log 2>nul
if not exist C:\ subst C: X:\spes\log
rem plain Windows PE may have no touch input: let the driver act as an absolute mouse
echo mouse> C:\touch.mouse
if exist X:\spes\SpesTouch\devcon.exe X:\spes\SpesTouch\devcon.exe install X:\spes\SpesTouch\SpesTouch.inf Root\SpesTouch > C:\devcon.txt 2>&1
if exist X:\spes\SpesTouch\devcon.exe X:\spes\SpesTouch\devcon.exe status Root\SpesTouch >> C:\devcon.txt 2>&1
start "" osk.exe
