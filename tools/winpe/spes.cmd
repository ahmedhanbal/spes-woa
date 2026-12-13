@echo off
rem Main window of the spes test Windows PE (see mkcard.sh). Internal disks stay offline (SanPolicy 4).
echo ======== spes: Windows PE is running ========
ver
echo CPUs: %NUMBER_OF_PROCESSORS%
echo.
echo -- disks (internal storage must say Offline)
echo list disk> %TEMP%\d.txt
diskpart /s %TEMP%\d.txt | findstr /i "Disk"
echo.
echo -- touch driver
if exist X:\spes\log\devcon.txt type X:\spes\log\devcon.txt
timeout /t 3 /nobreak >nul 2>&1
if exist C:\SpesTouch.log (type C:\SpesTouch.log) else echo no driver log
echo.
echo -- devices with a problem
pnputil /enum-devices /problem | findstr /i "Instance Problem"
echo.
echo Tap the keyboard below and type: ver
