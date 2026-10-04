@echo off
rem Copies C:\SpesModem.log next to this script (the flash drive).
copy /y C:\SpesModem.log "%~dp0SpesModem.log"
echo copied to %~dp0SpesModem.log
pause
