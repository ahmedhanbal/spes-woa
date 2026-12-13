@echo off
rem Run once as SYSTEM before the sign-in screen (HKLM\SYSTEM\Setup CmdLine, set by fix-user.ps1). Log: C:\spes\user.log
set L=C:\spes\user.log
set U=ahmed
set W=HKLM\SOFTWARE\Microsoft\Windows NT\CurrentVersion\Winlogon
echo ==== %date% %time% >> %L%
net user %U% /add >> %L% 2>&1
net localgroup Administrators %U% /add >> %L% 2>&1
wmic useraccount where "name='%U%'" set PasswordExpires=false >> %L% 2>&1
reg add "%W%" /v AutoAdminLogon /t REG_SZ /d 1 /f >> %L% 2>&1
reg add "%W%" /v DefaultUserName /t REG_SZ /d %U% /f >> %L% 2>&1
reg add "%W%" /v DefaultDomainName /t REG_SZ /d %COMPUTERNAME% /f >> %L% 2>&1
reg add "%W%" /v DefaultPassword /t REG_SZ /d "" /f >> %L% 2>&1
reg delete "%W%" /v AutoLogonCount /f >> %L% 2>&1
reg add HKLM\SOFTWARE\Policies\Microsoft\Windows\OOBE /v DisablePrivacyExperience /t REG_DWORD /d 1 /f >> %L% 2>&1
reg add HKLM\SYSTEM\Setup /v SetupType /t REG_DWORD /d 0 /f >> %L% 2>&1
reg add HKLM\SYSTEM\Setup /v CmdLine /t REG_SZ /d "" /f >> %L% 2>&1
call C:\spes\setup.cmd adduser
net user >> %L% 2>&1
