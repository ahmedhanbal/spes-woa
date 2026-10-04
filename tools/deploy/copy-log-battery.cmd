@echo off
rem Copies C:\SpesBattery.log (+ the install log) next to this script. The driver keeps the log
rem open for writing, so Notepad/copy get a sharing violation; .NET with ReadWrite sharing works.
powershell -NoProfile -Command "$s=[IO.File]::Open('C:\SpesBattery.log','Open','Read','ReadWrite'); $d=[IO.File]::Create('%~dp0SpesBattery.log'); $s.CopyTo($d); $d.Close(); $s.Close()" && echo copied to %~dp0SpesBattery.log
copy /y C:\spes\stage\install-battery.log "%~dp0install-battery.log" >nul 2>&1
pause
