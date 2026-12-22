# All graphics tests in a row (P11). Run it in the signed-in session, not over SSH. Results: results\ next to this script.
param([string]$Video)
$r = "$PSScriptRoot\results"
New-Item -ItemType Directory -Force $r | Out-Null
$started = Get-Date
if (-not $Video) { $Video = (Get-ChildItem "$env:USERPROFILE\Downloads\*.mp4", "$env:USERPROFILE\Videos\*.mp4" -ErrorAction SilentlyContinue | Sort-Object Length | Select-Object -First 1).FullName }

function Run($name, $exe, $arguments) {
  Write-Host "$name ..." -NoNewline
  $p = @{ FilePath = "$PSScriptRoot\$exe"; WorkingDirectory = $r; PassThru = $true; NoNewWindow = $true
          RedirectStandardOutput = "$r\$name.txt"; RedirectStandardError = "$r\$name.err.txt" }
  if ($arguments) { $p.ArgumentList = $arguments }
  $x = Start-Process @p
  $null = $x.Handle
  if ($x.WaitForExit(60000)) { $s = "exit code $($x.ExitCode)" } else { Stop-Process -Id $x.Id -Force; $s = 'HUNG, stopped after 60 s' }
  Write-Host " $s"
  "${name}: $s" | Add-Content "$r\summary.txt"
}

"==== $started" | Set-Content "$r\summary.txt"
Run 'opengl' 'glinfo.exe'
Run 'vulkan' 'vktest.exe'
Run 'd3d11' 'd3dtest.exe'
Run 'minprec' 'minprec.exe'
Run 'cbtest' 'cbtest.exe'
Run 'video-profiles' 'vidtest.exe'
if ($Video) { Run 'video-decode' 'vidtest.exe' @("`"$Video`"", "`"$r\frame.bmp`"") } else { 'video-decode: no mp4 found' | Add-Content "$r\summary.txt" }
# display driver resets and bugchecks since the start of the tests
Get-WinEvent -FilterHashtable @{ LogName = 'System'; StartTime = $started } -ErrorAction SilentlyContinue |
  Where-Object { $_.Id -in 4101, 1001, 14, 13 } | ForEach-Object { "event $($_.Id) $($_.ProviderName): $($_.Message)" } | Add-Content "$r\summary.txt"
Get-Content "$r\summary.txt"
