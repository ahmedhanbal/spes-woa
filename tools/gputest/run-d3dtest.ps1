[Console]::OutputEncoding=[Text.Encoding]::UTF8
$logLen = (Get-Item C:\SpesGpuW.log).Length
$p = Start-Process C:\spes\stage\SpesGpuW\d3dtest.exe -NoNewWindow -PassThru -RedirectStandardOutput C:\spes\d3d.out -RedirectStandardError C:\spes\d3d.err
$null = $p.Handle
if (-not $p.WaitForExit(60000)) { "TIMEOUT (pid $($p.Id))" } else { "exit code $($p.ExitCode)" }
Get-Content C:\spes\d3d.out, C:\spes\d3d.err
"---- KMD log since start"
$fs = [IO.File]::Open('C:\SpesGpuW.log','Open','Read','ReadWrite'); $fs.Seek($logLen,0) | Out-Null
(New-Object IO.StreamReader($fs)).ReadToEnd(); $fs.Close()
