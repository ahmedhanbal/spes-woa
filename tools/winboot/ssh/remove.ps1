# Undo setup.ps1
Stop-Service sshd -Force -ErrorAction SilentlyContinue
if (Test-Path 'C:\Program Files\OpenSSH\uninstall-sshd.ps1') { & powershell.exe -NoProfile -ExecutionPolicy Bypass -File 'C:\Program Files\OpenSSH\uninstall-sshd.ps1' }
Get-NetFirewallRule -Name 'spes-ssh' -ErrorAction SilentlyContinue | Remove-NetFirewallRule
foreach ($p in 'C:\Program Files\OpenSSH', 'C:\ProgramData\ssh', 'HKLM:\SOFTWARE\OpenSSH') { Remove-Item -Recurse -Force $p -ErrorAction SilentlyContinue }
if (Get-Service sshd -ErrorAction SilentlyContinue) { 'sshd is still there, restart and run this again' } else { 'Remote access is removed.' }
