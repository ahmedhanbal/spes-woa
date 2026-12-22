@echo off
rem microSD card slot. Needs the folders SpesRpm-arm64 (v0.12 or later, card power) and SpesSd-arm64 next to this script.
rem Restart afterwards. SpesRpm is only staged: it must never be restarted while Windows runs. Undo: undo-sdcard.cmd
net session >nul 2>&1
if errorlevel 1 (powershell -NoProfile -Command "Start-Process -Verb RunAs -FilePath '%~f0'" & exit /b)
cd /d "%~dp0"
for %%f in (SpesRpm-arm64\SpesRpm.inf SpesSd-arm64\SpesSd.inf SpesSd-arm64\devcon.exe) do if not exist %%f (echo %%f is missing next to this script. & pause & exit /b 1)
for %%c in (SpesRpm-arm64 SpesSd-arm64) do for %%s in (Root TrustedPublisher) do certutil -addstore -f %%s %%c\spes-woa-test.cer >nul
pnputil /add-driver SpesRpm-arm64\SpesRpm.inf
powershell -NoProfile -Command "$h = (Get-FileHash SpesRpm-arm64\SpesRpm.sys).Hash; $f = gci $env:windir\System32\DriverStore\FileRepository\spesrpm.inf_arm64_*\SpesRpm.sys | ? { (Get-FileHash $_).Hash -eq $h } | select -First 1; if (-not $f) { exit 1 }; Set-ItemProperty HKLM:\SYSTEM\CurrentControlSet\Services\SpesRpm ImagePath ('\SystemRoot\System32\DriverStore\FileRepository\' + $f.Directory.Name + '\SpesRpm.sys')"
if errorlevel 1 (echo Not installed: SpesRpm was not added. & pause & exit /b 1)
SpesSd-arm64\devcon.exe status Root\SpesSd | find "No matching" >nul
if errorlevel 1 (SpesSd-arm64\devcon.exe update SpesSd-arm64\SpesSd.inf Root\SpesSd) else (SpesSd-arm64\devcon.exe install SpesSd-arm64\SpesSd.inf Root\SpesSd)
echo Done. Restart Windows to use the card.
timeout /t 10 /nobreak >nul
