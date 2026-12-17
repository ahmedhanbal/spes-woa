@echo off
rem Removes the hardware OpenGL driver (12-opengl.cmd): apps fall back to Windows' own software OpenGL 1.1 again.
net session >nul 2>&1
if errorlevel 1 (powershell -NoProfile -Command "Start-Process -Verb RunAs -FilePath '%~f0'" & exit /b)
set L=C:\Windows\Logs\spes\install.log
md C:\Windows\Logs\spes 2>nul
echo ==== %date% %time% %~nx0 >> %L%
powershell -NoProfile -ExecutionPolicy Bypass -Command ^
  "$d = Get-PnpDevice -PresentOnly | Where-Object { $_.InstanceId -match '^ACPI\\(SPSG|TPZG)0610' } | Select-Object -First 1;" ^
  "if ($d) { $k = 'HKLM:\SYSTEM\CurrentControlSet\Control\Class\' + (Get-PnpDeviceProperty -InstanceId $d.InstanceId -KeyName DEVPKEY_Device_Driver).Data;" ^
  "  foreach ($v in 'OpenGLDriverName','OpenGLVersion','OpenGLFlags') { Remove-ItemProperty -Path $k -Name $v -ErrorAction SilentlyContinue } }" >> %L% 2>&1
reg add "HKLM\SOFTWARE\Spes\Gpu" /v WglEnable /t REG_DWORD /d 0 /f >> %L% 2>&1
del C:\Windows\System32\spesgpu_wgl.dll >> %L% 2>&1
rem libglapi.dll stays: another Mesa install may use it too, and it does nothing on its own
echo Hardware OpenGL removed. Restart Windows if an app still has it loaded.
timeout /t 20 /nobreak >nul
