@echo off
rem Collects everything needed to debug the drivers into C:\spes\logs. Changes nothing else.
net session >nul 2>&1
if errorlevel 1 (powershell -NoProfile -Command "Start-Process -Verb RunAs -FilePath '%~f0'" & exit /b)
cd /d "%~dp0"
set O=C:\spes\logs
md %O% 2>nul
echo Collecting logs, about half a minute...
copy /y C:\Spes*.log %O%\ >nul 2>&1
copy /y C:\spes\install.log %O%\ >nul 2>&1
copy /y C:\Windows\INF\setupapi.dev.log %O%\ >nul 2>&1
copy /y C:\Windows\Minidump\*.dmp %O%\ >nul 2>&1
pnputil /enum-devices /problem /ids > %O%\problem-devices.txt 2>&1
pnputil /enum-devices /connected > %O%\devices.txt 2>&1
pnputil /enum-drivers > %O%\drivers.txt 2>&1
driverquery /v /fo csv > %O%\driverquery.csv 2>&1
ipconfig > %O%\ip.txt 2>&1
powershell -NoProfile -Command "Get-PnpDevice -Class AudioEndpoint,MEDIA | Format-List FriendlyName,Status,InstanceId; Get-Service Audiosrv,AudioEndpointBuilder | Format-List Name,Status" > %O%\audio.txt 2>&1
wevtutil epl System %O%\System.evtx /ow:true /q:"*[System[TimeCreated[timediff(@SystemTime) <= 86400000]]]" 2>nul
wevtutil epl Microsoft-Windows-Audio/Operational %O%\Audio.evtx /ow:true 2>nul
echo.
type %O%\problem-devices.txt
echo.
echo Saved in %O%
timeout /t 30 /nobreak >nul
