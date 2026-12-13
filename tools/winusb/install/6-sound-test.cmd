@echo off
rem Sound, step 1: starts the sound processor (ADSP) with the firmware of this phone and looks for the two speaker amps.
rem NO sound yet. One try: the driver deletes C:\spes\audio.arm when it starts, so a crash cannot repeat.
rem Needs 3-battery (it sets up the I2C bus of the amps) and 5-wifi (it copied the firmware). Log: C:\SpesAudio.log
net session >nul 2>&1
if errorlevel 1 (powershell -NoProfile -Command "Start-Process -Verb RunAs -FilePath '%~f0'" & exit /b)
cd /d "%~dp0"
set L=C:\spes\install.log
echo ==== %date% %time% %~nx0 >> %L%
if not exist C:\spes\fw\image\adsp.mdt (echo Run 5-wifi first, it copies the firmware. & timeout /t 30 & exit /b 1)
certutil -addstore -f Root "SpesAudio\spes-woa-test.cer" >> %L% 2>&1
certutil -addstore -f TrustedPublisher "SpesAudio\spes-woa-test.cer" >> %L% 2>&1
echo on> C:\spes\audio.arm
echo on> C:\spes\amp.probe
SpesAudio\devcon.exe remove Root\SpesAudio >> %L% 2>&1
rem show only this run below
move /y C:\SpesAudio.log C:\SpesAudio.old.log >nul 2>&1
SpesAudio\devcon.exe install SpesAudio\SpesAudio.inf Root\SpesAudio >> %L% 2>&1
echo Waiting for the sound processor...
timeout /t 20 /nobreak >nul
find "***" C:\SpesAudio.log
find "aw87xxx" C:\SpesAudio.log
echo This window closes by itself.
timeout /t 30 /nobreak >nul
