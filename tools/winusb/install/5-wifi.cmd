@echo off
rem Wi-Fi. Starts the modem processor with the firmware of this phone (fw\image) and COPIES of its calibration partitions
rem (fw\efs): the driver only opens files under C:\spes\fw for reading and drops what the modem wants to write.
rem Guard: after a crash within 20 s the driver does not start again until C:\spes\wifi.boot is deleted (this script does).
rem Off switch: create C:\spes\modem.off. Log: C:\SpesWifi.log
net session >nul 2>&1
if errorlevel 1 (powershell -NoProfile -Command "Start-Process -Verb RunAs -FilePath '%~f0'" & exit /b)
cd /d "%~dp0"
set L=C:\spes\install.log
echo ==== %date% %time% %~nx0 >> %L%
certutil -addstore -f Root "SpesWifi\spes-woa-test.cer" >> %L% 2>&1
certutil -addstore -f TrustedPublisher "SpesWifi\spes-woa-test.cer" >> %L% 2>&1
for %%f in (image\modem.mdt image\wlanmdsp.mbn efs\modemst1.bin efs\modemst2.bin efs\fsg.bin efs\fsc.bin) do if not exist fw\%%f (echo fw\%%f is missing & timeout /t 30 & exit /b 1)
echo Copying the firmware...
xcopy /e /i /y /q fw C:\spes\fw >> %L% 2>&1
rem mobile data and SIM stay off for now
for %%f in (ipa.on data.on sim.on) do del C:\spes\fw\%%f 2>nul
del C:\spes\wifi.boot C:\spes\modem.off 2>nul
SpesWifi\devcon.exe remove Root\SpesWifi >> %L% 2>&1
SpesWifi\devcon.exe install SpesWifi\SpesWifi.inf Root\SpesWifi >> %L% 2>&1
SpesWifi\devcon.exe status Root\SpesWifi >> %L% 2>&1
echo.
SpesWifi\devcon.exe status Root\SpesWifi
echo.
rem the modem starts only once per boot: if another version already started it, this one refuses until the next boot
echo Turning off in 20 s. Start Windows again, wait a minute, then look for networks in the Wi-Fi settings.
shutdown /s /t 20
timeout /t 15 /nobreak >nul
