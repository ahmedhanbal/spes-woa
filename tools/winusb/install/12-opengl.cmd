@echo off
rem Hardware OpenGL (docs/spes/P11_graphics_apis.md, stage A): registers Mesa freedreno's OpenGL driver for the Adreno 610.
rem Needs the GPU driver (step 2) and the files spesgpu_wgl.dll + libglapi.dll next to this script (Mesa CI artifact).
rem Experimental: frames are copied by the CPU (slow), only ARM64 apps. Undo: undo-opengl.cmd. Off switch without undo:
rem HKLM\SOFTWARE\Spes\Gpu WglEnable = 0. Log: HKLM\SOFTWARE\Spes\Gpu UmdLog = 1 -> C:\Windows\Logs\spes\wgl-<pid>.log
net session >nul 2>&1
if errorlevel 1 (powershell -NoProfile -Command "Start-Process -Verb RunAs -FilePath '%~f0'" & exit /b)
cd /d "%~dp0"
set L=C:\Windows\Logs\spes\install.log
md C:\Windows\Logs\spes 2>nul
echo ==== %date% %time% %~nx0 >> %L%
for %%f in (spesgpu_wgl.dll libglapi.dll) do if not exist %%f (echo %%f is missing next to this script & timeout /t 30 & exit /b 1)
copy /y spesgpu_wgl.dll C:\Windows\System32\ >> %L% 2>&1
copy /y libglapi.dll C:\Windows\System32\ >> %L% 2>&1
reg add "HKLM\SOFTWARE\Spes\Gpu" /v WglEnable /t REG_DWORD /d 1 /f >> %L% 2>&1
rem Windows' opengl32.dll asks the display driver for its OpenGL driver: these values in the adapter's driver key answer it
powershell -NoProfile -ExecutionPolicy Bypass -Command ^
  "$d = Get-PnpDevice -PresentOnly | Where-Object { $_.InstanceId -match '^ACPI\\(SPSG|TPZG)0610' } | Select-Object -First 1;" ^
  "if (-not $d) { 'GPU device not found'; exit 1 };" ^
  "$k = 'HKLM:\SYSTEM\CurrentControlSet\Control\Class\' + (Get-PnpDeviceProperty -InstanceId $d.InstanceId -KeyName DEVPKEY_Device_Driver).Data;" ^
  "New-ItemProperty -Path $k -Name OpenGLDriverName -PropertyType MultiString -Value 'spesgpu_wgl.dll' -Force | Out-Null;" ^
  "New-ItemProperty -Path $k -Name OpenGLVersion -PropertyType DWord -Value 1 -Force | Out-Null;" ^
  "New-ItemProperty -Path $k -Name OpenGLFlags -PropertyType DWord -Value 1 -Force | Out-Null;" ^
  "'OpenGL driver registered in ' + $k" >> %L% 2>&1
type %L% | find "OpenGL driver registered" >nul
if errorlevel 1 (echo Registration failed, see %L% & timeout /t 30 & exit /b 1)
echo.
echo Hardware OpenGL is registered. Apps started from now on use it; if one still reports "GDI Generic", restart Windows.
echo If an OpenGL app stops working: undo-opengl.cmd
timeout /t 30 /nobreak >nul
