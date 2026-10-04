@echo off
net session >nul 2>&1 || (powershell -NoProfile -Command "Start-Process -Verb RunAs -FilePath '%~f0'" & exit /b)
chcp 65001 >nul
rem SpesBattery, step 2: installs ONLY from C:\spes\stage\SpesBattery (copied there by the
rem flash drive's install.cmd). Safe to run again any time, also from the desktop copy.
rem Optional %1 = flash drive folder to copy the logs back to.
set STAGE=C:\spes\stage\SpesBattery
set L=C:\spes\stage\install-battery.log
set "BACK=%~1"
cd /d "%STAGE%" || (echo %STAGE% missing & pause & exit /b 1)
if not exist devcon.exe (echo devcon.exe missing in %STAGE% & pause & exit /b 1)
if not exist SpesBattery.inf (echo SpesBattery.inf missing in %STAGE% & pause & exit /b 1)
echo [%date% %time%] install SpesBattery from %STAGE% >> "%L%"
certutil -addstore -f Root spes-woa-test.cer >> "%L%" 2>&1
certutil -addstore -f TrustedPublisher spes-woa-test.cer >> "%L%" 2>&1
devcon.exe remove Root\SpesBattery >> "%L%" 2>&1
devcon.exe install SpesBattery.inf Root\SpesBattery >> "%L%" 2>&1
echo devcon exit %errorlevel% >> "%L%"
type "%L%"
echo.
if "%BACK%"=="" goto :done
echo Waiting 30 s for the hub/flash drive, then copying logs to %BACK% ...
timeout /t 30 /nobreak >nul
rem the driver keeps its log open for writing: plain copy/Notepad get a sharing violation
powershell -NoProfile -Command "$s=[IO.File]::Open('C:\SpesBattery.log','Open','Read','ReadWrite'); $d=[IO.File]::Create('%BACK%\SpesBattery.log'); $s.CopyTo($d); $d.Close(); $s.Close()" && echo copied SpesBattery.log || echo flash drive not back: logs stay in C:\SpesBattery.log and %L%
copy /y "%L%" "%BACK%\install-battery.log" >nul 2>&1
:done
echo Driver log: C:\SpesBattery.log (copy-log-battery.cmd on the flash drive copies it)
pause
