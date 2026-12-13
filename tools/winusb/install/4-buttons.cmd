@echo off
rem Power and volume buttons. Log: C:\SpesButtons.log
net session >nul 2>&1
if errorlevel 1 (powershell -NoProfile -Command "Start-Process -Verb RunAs -FilePath '%~f0'" & exit /b)
cd /d "%~dp0"
set L=C:\spes\install.log
echo ==== %date% %time% %~nx0 >> %L%
certutil -addstore -f Root "SpesButtons\spes-woa-test.cer" >> %L% 2>&1
certutil -addstore -f TrustedPublisher "SpesButtons\spes-woa-test.cer" >> %L% 2>&1
SpesButtons\devcon.exe remove Root\SpesButtons >> %L% 2>&1
SpesButtons\devcon.exe install SpesButtons\SpesButtons.inf Root\SpesButtons >> %L% 2>&1
SpesButtons\devcon.exe status Root\SpesButtons >> %L% 2>&1
echo.
SpesButtons\devcon.exe status Root\SpesButtons
rem the power button would start standby, which crashes with the GPU driver: do nothing instead
powercfg /setacvalueindex SCHEME_CURRENT SUB_BUTTONS PBUTTONACTION 0 >> %L% 2>&1
powercfg /setdcvalueindex SCHEME_CURRENT SUB_BUTTONS PBUTTONACTION 0 >> %L% 2>&1
powercfg /setactive SCHEME_CURRENT >> %L% 2>&1
for %%t in (monitor standby) do for %%p in (ac dc) do powercfg /change %%t-timeout-%%p 0 >> %L% 2>&1
rem a short press locks Windows: powerlock.exe listens to the button, because the driver cannot press Win+L without looking like
rem a keyboard (that could stop the touch keyboard from opening by itself)
md C:\spes\bin 2>nul
taskkill /f /im powerlock.exe >nul 2>&1
copy /y winboot\powerlock.exe C:\spes\bin\ >> %L% 2>&1
reg add "HKLM\SOFTWARE\Microsoft\Windows\CurrentVersion\Run" /v SpesPowerLock /t REG_SZ /d C:\spes\bin\powerlock.exe /f >> %L% 2>&1
explorer.exe C:\spes\bin\powerlock.exe
echo.
echo Try the volume buttons. A short press on the power button locks Windows.
echo This window closes by itself.
timeout /t 30 /nobreak >nul
