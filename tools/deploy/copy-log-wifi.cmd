@echo off
rem Copies C:\SpesWifi.log next to this script (the flash drive).
copy /y C:\SpesWifi.log "%~dp0SpesWifi.log"
echo copied to %~dp0SpesWifi.log
pause
