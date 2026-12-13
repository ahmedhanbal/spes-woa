@echo off
rem Sound: the battery driver again (it now shares the I2C bus with the amps), the sound processor, the Windows speaker.
rem The sound processor starts only once per boot, so the phone restarts at the end. If it crashes while starting it stays
rem off at the next start: the driver deletes C:\spes\audio.arm first and writes it again only when the speaker works.
rem Logs: C:\SpesAudio.log, C:\SpesSpeaker.log. Off switch: undo-sound.cmd
net session >nul 2>&1
if errorlevel 1 (powershell -NoProfile -Command "Start-Process -Verb RunAs -FilePath '%~f0'" & exit /b)
cd /d "%~dp0"
set L=C:\spes\install.log
echo ==== %date% %time% %~nx0 >> %L%
if not exist C:\spes\fw\image\adsp.mdt (echo Run 5-wifi first, it copies the firmware. & timeout /t 30 & exit /b 1)
del C:\spes\audio.arm C:\spes\amp.probe 2>nul
rem L14 (1.8 V) feeds the output stage of the sound chip and is off unless somebody asks the power controller for it.
rem SpesRpm does that once per boot when these files exist. Never reinstall it while it runs: a second handshake crashed topaz.
echo on> C:\spes\rpm.on
echo on> C:\spes\rpm.l14
certutil -addstore -f Root "SpesRpm\spes-woa-test.cer" >> %L% 2>&1
certutil -addstore -f TrustedPublisher "SpesRpm\spes-woa-test.cer" >> %L% 2>&1
SpesRpm\devcon.exe status Root\SpesRpm | find "running" >nul
if errorlevel 1 SpesRpm\devcon.exe install SpesRpm\SpesRpm.inf Root\SpesRpm >> %L% 2>&1
echo Installing the sound drivers...
certutil -addstore -f Root "SpesSpeaker\spes-woa-test.cer" >> %L% 2>&1
certutil -addstore -f TrustedPublisher "SpesSpeaker\spes-woa-test.cer" >> %L% 2>&1
SpesSpeaker\devcon.exe remove Root\SpesSpeaker >> %L% 2>&1
certutil -addstore -f Root "SpesAudio\spes-woa-test.cer" >> %L% 2>&1
certutil -addstore -f TrustedPublisher "SpesAudio\spes-woa-test.cer" >> %L% 2>&1
SpesAudio\devcon.exe remove Root\SpesAudio >> %L% 2>&1
SpesAudio\devcon.exe install SpesAudio\SpesAudio.inf Root\SpesAudio >> %L% 2>&1
certutil -addstore -f Root "SpesBattery\spes-woa-test.cer" >> %L% 2>&1
certutil -addstore -f TrustedPublisher "SpesBattery\spes-woa-test.cer" >> %L% 2>&1
SpesBattery\devcon.exe remove Root\SpesBattery >> %L% 2>&1
SpesBattery\devcon.exe install SpesBattery\SpesBattery.inf Root\SpesBattery >> %L% 2>&1
SpesSpeaker\devcon.exe install SpesSpeaker\SpesSpeaker.inf Root\SpesSpeaker >> %L% 2>&1
for %%d in (SpesRpm SpesBattery SpesAudio SpesSpeaker) do SpesSpeaker\devcon.exe status Root\%%d
move /y C:\SpesAudio.log C:\SpesAudio.old.log >nul 2>&1
del C:\SpesSpeaker.log 2>nul
echo on> C:\spes\audio.arm
echo.
echo Restarting in 20 s. Then wait a minute and play something QUIETLY first.
shutdown /r /t 20
timeout /t 15 /nobreak >nul
