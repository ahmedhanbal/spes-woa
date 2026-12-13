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
set DC=X:\spes\SpesTouch\devcon.exe
if not exist %DC% goto osk
%DC% install X:\spes\SpesTouch\SpesTouch.inf Root\SpesTouch > C:\devcon.txt 2>&1
call :wait
rem The HID side: inbox hidvhf.inf needs mshidkmdf.inf, which PE lacks. mkcard.sh adds it; SpesVhf.inf is the fallback.
%DC% status HID_DEVICE_SYSTEM_VHF > C:\vhf.txt 2>&1
type C:\vhf.txt >> C:\devcon.txt
find "running" C:\vhf.txt >nul
if not errorlevel 1 goto report
%DC% update X:\spes\SpesVhf\SpesVhf.inf HID_DEVICE_SYSTEM_VHF >> C:\devcon.txt 2>&1
call :wait
:report
rem the touch driver copies C:\toram.txt into its ramoops log
type C:\devcon.txt > C:\report.tmp
%DC% status HID* >> C:\report.tmp 2>&1
%DC% status =Mouse >> C:\report.tmp 2>&1
pnputil /enum-devices /problem >> C:\report.tmp 2>&1
ren C:\report.tmp toram.txt
:osk
start "" osk.exe
goto :eof

rem 4 s by the clock
:wait
set /a N=4
:tick
set S=%TIME:~6,2%
:same
if "%TIME:~6,2%"=="%S%" goto same
set /a N-=1
if %N% gtr 0 goto tick
goto :eof
