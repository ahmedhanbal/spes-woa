@echo off
rem Sound off: removes the speaker and keeps the sound processor off
net session >nul 2>&1
if errorlevel 1 (powershell -NoProfile -Command "Start-Process -Verb RunAs -FilePath '%~f0'" & exit /b)
cd /d "%~dp0"
set L=C:\spes\install.log
echo ==== %date% %time% %~nx0 >> %L%
del C:\spes\audio.arm C:\spes\rpm.on C:\spes\rpm.l14 2>nul
SpesSpeaker\devcon.exe remove Root\SpesSpeaker >> %L% 2>&1
SpesAudio\devcon.exe remove Root\SpesAudio >> %L% 2>&1
echo Sound is off. Restart the phone.
timeout /t 10 /nobreak >nul
