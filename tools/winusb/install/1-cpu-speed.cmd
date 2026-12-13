@echo off
rem CPU speed: the bootloader leaves the fast cores at 300 MHz. Takes effect at once. Undo: delete C:\spes\cpu.max, restart
net session >nul 2>&1
if errorlevel 1 (powershell -NoProfile -Command "Start-Process -Verb RunAs -FilePath '%~f0'" & exit /b)
cd /d "%~dp0"
set L=C:\spes\install.log
echo ==== %date% %time% %~nx0 >> %L%
certutil -addstore -f Root "SpesCpu\spes-woa-test.cer" >> %L% 2>&1
certutil -addstore -f TrustedPublisher "SpesCpu\spes-woa-test.cer" >> %L% 2>&1
echo on> C:\spes\cpu.max
SpesCpu\devcon.exe status Root\SpesCpu | find "running" >nul
if errorlevel 1 (SpesCpu\devcon.exe install SpesCpu\SpesCpu.inf Root\SpesCpu >> %L% 2>&1) else (SpesCpu\devcon.exe restart Root\SpesCpu >> %L% 2>&1)
SpesCpu\devcon.exe status Root\SpesCpu >> %L% 2>&1
type C:\SpesCpu.log >> %L%
echo.
SpesCpu\devcon.exe status Root\SpesCpu
echo.
find "perf_state ->" C:\SpesCpu.log
echo.
echo Done. Check the speed in Task Manager, Performance, CPU.
echo This window closes by itself.
timeout /t 30 /nobreak >nul
