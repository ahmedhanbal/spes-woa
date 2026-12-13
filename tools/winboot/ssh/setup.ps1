# Remote access for development: OpenSSH server, login only with the key next to this script, only from the local network.
# Called by 11-remote-access.cmd as administrator. Remove with undo-remote-access.cmd.
$ErrorActionPreference = 'Stop'
$here = $PSScriptRoot; $dir = 'C:\Program Files\OpenSSH'; $data = 'C:\ProgramData\ssh'
$key = (Get-Content "$here\spes_win.pub" -Raw).Trim()
if ($key -notmatch '^ssh-ed25519 \S+ \S+$') { throw 'spes_win.pub is not a public key' }
if (Get-Service sshd -ErrorAction SilentlyContinue) { Stop-Service sshd -Force }
$tmp = Join-Path $env:TEMP 'spes-openssh'
Remove-Item -Recurse -Force $tmp -ErrorAction SilentlyContinue
Expand-Archive "$here\OpenSSH-ARM64.zip" $tmp -Force
foreach ($f in 'sshd.exe', 'sshd-session.exe', 'sshd-auth.exe', 'install-sshd.ps1') {
    $s = Get-AuthenticodeSignature "$tmp\OpenSSH-ARM64\$f"
    if ($s.Status -ne 'Valid' -or $s.SignerCertificate.Subject -notmatch 'O=Microsoft Corporation') { throw "$f is not signed by Microsoft: $($s.Status)" }
}
New-Item -ItemType Directory -Force $dir, $data | Out-Null
Copy-Item -Recurse -Force "$tmp\OpenSSH-ARM64\*" $dir
Remove-Item -Recurse -Force $tmp
& powershell.exe -NoProfile -ExecutionPolicy Bypass -File "$dir\install-sshd.ps1" | Out-Null
# the firewall rule first: the service must never be reachable from outside the local network
Get-NetFirewallRule -Name 'OpenSSH-Server-In-TCP', 'spes-ssh' -ErrorAction SilentlyContinue | Remove-NetFirewallRule
New-NetFirewallRule -Name 'spes-ssh' -DisplayName 'spes remote access (SSH, local network only)' -Direction Inbound -Protocol TCP `
    -LocalPort 22 -RemoteAddress LocalSubnet -Action Allow -Profile Any -Program "$dir\sshd.exe" | Out-Null
@'
Port 22
PubkeyAuthentication yes
PasswordAuthentication no
KbdInteractiveAuthentication no
PermitEmptyPasswords no
AllowUsers ahmed
AllowTcpForwarding no
Subsystem sftp sftp-server.exe
Match Group administrators
       AuthorizedKeysFile __PROGRAMDATA__/ssh/administrators_authorized_keys
'@ | Set-Content -Encoding ascii "$data\sshd_config"
Set-Content -Encoding ascii "$data\administrators_authorized_keys" $key
& icacls.exe "$data\administrators_authorized_keys" /inheritance:r /grant '*S-1-5-32-544:F' /grant '*S-1-5-18:F' | Out-Null
New-Item -Path 'HKLM:\SOFTWARE\OpenSSH' -Force | Out-Null
New-ItemProperty -Path 'HKLM:\SOFTWARE\OpenSSH' -Name DefaultShell -PropertyType String -Force -Value "$env:SystemRoot\System32\WindowsPowerShell\v1.0\powershell.exe" | Out-Null
Set-Service sshd -StartupType Automatic
Start-Service sshd
Start-Sleep 2
& "$dir\ssh-keygen.exe" -lf "$data\ssh_host_ed25519_key.pub" | Tee-Object 'C:\spes\ssh-host-key.txt'
Get-Service sshd | Format-Table Name, Status, StartType
Get-NetIPAddress -AddressFamily IPv4 | Where-Object { $_.IPAddress -notmatch '^(127|169\.254)\.' } | ForEach-Object { "Address: $($_.IPAddress)" } | Tee-Object 'C:\spes\ip.txt'
'RESULT: OK'
