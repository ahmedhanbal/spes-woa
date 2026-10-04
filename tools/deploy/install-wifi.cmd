@echo off
net session >nul 2>&1 || (powershell -NoProfile -Command "Start-Process -Verb RunAs -FilePath '%~f0'" & exit /b)
chcp 65001 >nul
rem SpesWifi: Wi-Fi adapter for Windows (WiFiCx). It boots the modem on every Windows start, so the
rem SpesModem device is removed first (never both). Run it right after a reboot (cold modem).
rem To keep the modem off: create C:\spes\modem.off. Log: C:\SpesWifi.log (copy-log-wifi.cmd).
cd /d "%~dp0"
set L=%~dp0install.log
echo [%date% %time%] install SpesWifi >> "%L%"
if exist fw\image\modem.mdt (
  echo copying firmware to C:\spes\fw ...
  xcopy /e /i /y /q fw C:\spes\fw >> "%L%" 2>&1
)
if not exist C:\spes\fw\image\modem.mdt (
  echo C:\spes\fw\image\modem.mdt missing: run SpesModem\install.cmd once first >> "%L%"
  type "%L%"
  pause
  exit /b 1
)
devcon.exe remove Root\SpesModem >> "%L%" 2>&1
del /f /q C:\spes\wifi.boot >nul 2>&1
del /f /q C:\spes\modem.off >nul 2>&1
echo armed > C:\spes\modem.arm
certutil -addstore -f Root spes-woa-test.cer >> "%L%" 2>&1
certutil -addstore -f TrustedPublisher spes-woa-test.cer >> "%L%" 2>&1
devcon.exe remove Root\SpesWifi >> "%L%" 2>&1
devcon.exe install SpesWifi.inf Root\SpesWifi >> "%L%" 2>&1
echo devcon exit %errorlevel% >> "%L%"
type "%L%"
echo.
echo Wait 30 s before rebooting (boot guard). After a reboot Wi-Fi comes up by itself in ~30 s.
echo Then: Settings - Network - Wi-Fi, connect; afterwards run copy-log.cmd.
pause
