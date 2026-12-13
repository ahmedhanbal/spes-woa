@echo off
rem First program in the spes test Windows PE (see mkcard.sh). Internal disks stay offline (SanPolicy 4).
wpeinit
cls
echo ==================================================
echo   spes: Windows PE is running
echo ==================================================
ver
echo CPUs: %NUMBER_OF_PROCESSORS%   %PROCESSOR_IDENTIFIER%
echo.
echo Disks (internal storage must say Offline):
echo list disk> %TEMP%\d.txt
diskpart /s %TEMP%\d.txt
echo Devices with a problem:
pnputil /enum-devices /problem | findstr /i "Instance Problem"
echo.
echo Done. A USB keyboard works here if the OTG port does.
