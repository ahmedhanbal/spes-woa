@echo off
rem Battery icon: reads the MAX77729 gauge, writes nothing to it. Log: C:\SpesBattery.log
net session >nul 2>&1
if errorlevel 1 (powershell -NoProfile -Command "Start-Process -Verb RunAs -FilePath '%~f0'" & exit /b)
cd /d "%~dp0"
set L=C:\spes\install.log
echo ==== %date% %time% %~nx0 >> %L%
certutil -addstore -f Root "SpesBattery\spes-woa-test.cer" >> %L% 2>&1
certutil -addstore -f TrustedPublisher "SpesBattery\spes-woa-test.cer" >> %L% 2>&1
SpesBattery\devcon.exe remove Root\SpesBattery >> %L% 2>&1
SpesBattery\devcon.exe install SpesBattery\SpesBattery.inf Root\SpesBattery >> %L% 2>&1
SpesBattery\devcon.exe status Root\SpesBattery >> %L% 2>&1
echo.
SpesBattery\devcon.exe status Root\SpesBattery
echo.
type C:\SpesBattery.log | find "poll: "
echo.
echo The battery icon shows up next to the clock.
echo This window closes by itself.
timeout /t 30 /nobreak >nul
