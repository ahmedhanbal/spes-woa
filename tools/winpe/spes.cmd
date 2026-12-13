@echo off
rem Main window of the spes test Windows PE (see mkcard.sh). Only tools that PE image 1 has: no findstr, timeout, sc.
rem Nothing typed for TRIES x 5 s and no tap seen: restart, so the driver log can be read from recovery.
setlocal enabledelayedexpansion
set TRIES=24
:loop
cls
echo ======== spes: Windows PE is running ========
echo CPUs: %NUMBER_OF_PROCESSORS%
echo.
echo -- driver install
type C:\devcon.txt
echo.
echo -- touch driver log
if not exist C:\SpesTouch.log echo NO LOG: the driver did not start
if exist C:\SpesTouch.log find "VhfStart" C:\SpesTouch.log
if exist C:\SpesTouch.log find "chip_id " C:\SpesTouch.log
if exist C:\SpesTouch.log find "error" C:\SpesTouch.log
set TAPS=0
if exist C:\SpesTouch.log for /f "tokens=3 delims=:" %%a in ('find /c "down" C:\SpesTouch.log') do set /a TAPS=%%a
echo.
echo TAPS SEEN BY THE DRIVER: %TAPS%
if not "%TAPS%"=="0" goto ready
set /a TRIES-=1
set /a LEFT=TRIES*5
echo Tap the screen a few times. Restart in %LEFT% s if no tap arrives.
if %TRIES% leq 0 wpeutil reboot
call :wait
goto loop
:ready
echo.
echo The driver sees taps. Try the keyboard below: type ver and tap Enter.
echo Restart with: wpeutil reboot
endlocal
goto :eof

rem 5 s by the clock (ping returns at once when there is no network stack)
:wait
set /a N=5
:tick
set S=%TIME:~6,2%
:same
if "%TIME:~6,2%"=="%S%" goto same
set /a N-=1
if %N% gtr 0 goto tick
goto :eof
