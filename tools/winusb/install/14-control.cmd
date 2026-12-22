@echo off
rem Spes Control: one window for restarts, brightness, rotation and the GPU switches. Undo: undo-control.cmd
rem Needs SpesControl.exe next to this script. No driver, no restart.
net session >nul 2>&1
if errorlevel 1 (powershell -NoProfile -Command "Start-Process -Verb RunAs -FilePath '%~f0'" & exit /b)
cd /d "%~dp0"
set D=%SystemRoot%\System32\spes
if not exist SpesControl.exe (echo SpesControl.exe is missing next to this script. & pause & exit /b 1)
if not exist "%D%" md "%D%"
taskkill /im SpesControl.exe >nul 2>&1
timeout /t 1 /nobreak >nul
copy /y SpesControl.exe "%D%\" || (echo Not installed: close Spes Control and try again. & pause & exit /b 1)
powershell -NoProfile -Command "$s = New-Object -ComObject WScript.Shell; foreach ($f in [Environment]::GetFolderPath('CommonPrograms'), [Environment]::GetFolderPath('CommonDesktopDirectory')) { $l = $s.CreateShortcut($f + '\Spes Control.lnk'); $l.TargetPath = $env:D + '\SpesControl.exe'; $l.WorkingDirectory = $env:D; $l.Save() }"
echo Done. Spes Control is on the desktop and in the Start menu.
timeout /t 10 /nobreak >nul
