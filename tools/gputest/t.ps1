param([string]$Mode = 'clear', [string]$Dbg = '')
[Console]::OutputEncoding=[Text.Encoding]::UTF8
# no devcon restart: a PnP restart waits for DWM to release the adapter and holds the PnP lock
# (explorer/network/sshd hung). SpesGpuW v0.25+ recovers a wedged GPU on the next submit.
$logLen = (Get-Item C:\SpesGpuW.log).Length
$args2 = @($Mode); if ($Dbg) { $args2 += $Dbg }
$p = Start-Process C:\spes\stage\SpesGpuW\d3dtest.exe -ArgumentList $args2 -NoNewWindow -PassThru -RedirectStandardOutput C:\spes\d3d.out -RedirectStandardError C:\spes\d3d.err
$null = $p.Handle
if (-not $p.WaitForExit(60000)) { "TIMEOUT" } else { "exit code $($p.ExitCode)" }
Get-Content C:\spes\d3d.out, C:\spes\d3d.err | Where-Object { $_ -notmatch '^\s+\S+\+0x' }
$fs = [IO.File]::Open('C:\SpesGpuW.log','Open','Read','ReadWrite'); $fs.Seek($logLen,0) | Out-Null
(New-Object IO.StreamReader($fs)).ReadToEnd() -split "`n" | Where-Object { $_ -match 'hang|wedged|fault|IB[12] |^\s+[0-9a-f]+[*:] ' }; $fs.Close()
