@echo off
rem GPU driver with the desktop (dwm.exe only) drawn by it. Without umd.enable dwm.exe crash-loops: black screen, only the
rem cursor and white streaks [measured on spes, same on topaz]. The guard file keeps it from starting before the next boot.
net session >nul 2>&1
if errorlevel 1 (powershell -NoProfile -Command "Start-Process -Verb RunAs -FilePath '%~f0'" & exit /b)
cd /d "%~dp0"
set L=C:\spes\install.log
rem replacing the driver while the desktop is drawn by it can freeze the phone
SpesGpuW\devcon.exe status ACPI\*G0610 | find "running" >nul
if not errorlevel 1 (
  echo The GPU driver is in use. Shut down, pick "Windows without GPU" in the menu and run this again.
  timeout /t 30 /nobreak >nul
  exit /b 1
)
echo ==== %date% %time% %~nx0 >> %L%
certutil -addstore -f Root "SpesGpuW\spes-woa-test.cer" >> %L% 2>&1
certutil -addstore -f TrustedPublisher "SpesGpuW\spes-woa-test.cer" >> %L% 2>&1
md C:\spes\fw\gpu 2>nul
copy /y fw\gpu\*.* C:\spes\fw\gpu\ >> %L% 2>&1
copy /y spesgpu_d3d10.dll C:\Windows\System32\ >> %L% 2>&1
rem stock speeds of spes: 320 465 600 785 1025 1114.8 MHz. Never 1260, that is topaz. 600 until it is known to be stable.
echo 600> C:\spes\gpu.mhz
echo on> C:\spes\umd.enable
echo on> C:\spes\umd.dwmonly
md C:\ProgramData\spes 2>nul
icacls C:\ProgramData\spes /grant *S-1-1-0:(OI)(CI)M >> %L% 2>&1
echo on> C:\ProgramData\spes\umd.log.enable
rem turning the screen off or standby crashed topaz with this driver (PDC watchdog 0x14F)
for %%t in (monitor standby) do for %%p in (ac dc) do powercfg /change %%t-timeout-%%p 0 >> %L% 2>&1
reg add "HKLM\SYSTEM\CurrentControlSet\Control\GraphicsDrivers\Scheduler" /v EnablePreemption /t REG_DWORD /d 0 /f >> %L% 2>&1
rem forget the device with the old driver, so that the next normal start takes the new one
for %%i in (SPSG0610 TPZG0610) do pnputil /remove-device "ACPI\%%i\0" >> %L% 2>&1
echo guard> C:\spes\gpuw.guard
echo Installing. The screen may go black: wait, the phone turns itself off within a minute.
shutdown /s /t 60 /c "spes: GPU driver installed"
pnputil /add-driver SpesGpuW\SpesGpuW.inf /install >> %L% 2>&1
SpesGpuW\devcon.exe status ACPI\*G0610 >> %L% 2>&1
del C:\spes\gpuw.guard
echo Done, turning off. Start Windows again with Continue in the menu.
echo If the screen stays black then: hold Power, pick "Windows without GPU", run undo-gpu.
echo This window closes by itself.
timeout /t 30 /nobreak >nul
