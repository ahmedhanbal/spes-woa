@echo off
net session >nul 2>&1 || (powershell -NoProfile -Command "Start-Process -Verb RunAs -FilePath '%~f0'" & exit /b)
chcp 65001 >nul
rem SpesModem: copies the modem firmware (fw\ next to this script) to C:\spes\fw, arms one
rem modem boot (C:\spes\modem.arm, the driver deletes it when it starts) and installs the driver.
rem The modem must be cold: boot Windows WITHOUT running "Modem test" in the UEFI menu.
cd /d "%~dp0"
set L=%~dp0install.log
echo [%date% %time%] install SpesModem >> "%L%"
if exist fw\image\modem.mdt (
  echo copying firmware to C:\spes\fw ...
  xcopy /e /i /y /q fw C:\spes\fw >> "%L%" 2>&1
) else (
  echo no fw\ next to the script, keeping C:\spes\fw >> "%L%"
)
if not exist C:\spes\fw\image\modem.mdt (
  echo C:\spes\fw\image\modem.mdt missing! >> "%L%"
  type "%L%"
  pause
  exit /b 1
)
echo armed > C:\spes\modem.arm
certutil -addstore -f Root spes-woa-test.cer >> "%L%" 2>&1
certutil -addstore -f TrustedPublisher spes-woa-test.cer >> "%L%" 2>&1
devcon.exe remove Root\SpesModem >> "%L%" 2>&1
devcon.exe install SpesModem.inf Root\SpesModem >> "%L%" 2>&1
echo devcon exit %errorlevel% >> "%L%"
type "%L%"
echo.
echo Wait ~2 minutes, then copy C:\SpesModem.log to the flash drive (copy-log.cmd).
pause
