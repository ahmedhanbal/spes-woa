# Graphics for all apps: Direct3D 11, OpenGL, Vulkan, video decoding, plus the drivers with the shutdown fixes.
# Started by 13-graphics.cmd and undo-graphics.cmd (docs/spes/P11_graphics_apis.md). What was there before goes to
# C:\ProgramData\spes\graphics-backup once, and undo brings exactly that back.
param([switch]$Undo)
$ErrorActionPreference = 'Continue'
$src = $PSScriptRoot
$sys = "$env:SystemRoot\System32"
$bak = "$env:ProgramData\spes\graphics-backup"
$log = "$env:SystemRoot\Logs\spes\install.log"
$gpu = 'HKLM:\SOFTWARE\Spes\Gpu'
$vk  = 'HKLM:\SOFTWARE\Khronos\Vulkan\Drivers'
$dlls = 'spesgpu_d3d10.dll', 'spesgpu_wgl.dll', 'libglapi.dll', 'spesgpu_vk.dll', 'spesgpu_icd.json', 'vulkan-1.dll'
# the graphics driver last: it restarts the screen. Wi-Fi before it: it may cut a remote session
$drivers = 'SpesTouch', 'SpesBattery', 'SpesButtons', 'SpesCpu', 'SpesBacklight', 'SpesAudio', 'SpesSpeaker', 'SpesModem',
           'SpesVenus', 'SpesWifi', 'SpesWwan', 'SpesGpuW'
New-Item -ItemType Directory -Force (Split-Path $log) | Out-Null
$wwanId = (Get-CimInstance Win32_PnPEntity -Filter "Service='SpesWwan'" | Select-Object -First 1).PNPDeviceID
$wwanId = if ($wwanId) { '^' + [regex]::Escape($wwanId) + '$' } else { '^$' }

function Say($t) { Write-Host $t; Add-Content $log "$(Get-Date -f 'HH:mm:ss') $t" }

# pnputil waits for the old driver to stop; an old driver that hangs must not block the rest
function Pnp([string[]]$a, $exe = 'pnputil.exe') {
  $o = New-TemporaryFile
  $p = Start-Process $exe -ArgumentList $a -NoNewWindow -PassThru -RedirectStandardOutput $o
  $null = $p.Handle
  $done = $p.WaitForExit(90000)
  Get-Content $o | Where-Object { $_ -match '\S' } | ForEach-Object { Add-Content $log "    $_" }
  Remove-Item $o -ErrorAction SilentlyContinue
  if (-not $done) { Say "  still busy after 90 s, going on: the restart finishes it"; return $false }
  return $p.ExitCode -in 0, 1, 259, 3010   # 1: devcon, restart needed
}

function Device($service) { Get-CimInstance Win32_PnPEntity -Filter "Service='$service'" | Select-Object -First 1 }

# The file a service runs. The INF name that Windows shows for a device can be older than that, so it is not used here
function Running($service) {
  $p = (Get-ItemProperty "HKLM:\SYSTEM\CurrentControlSet\Services\$service" -ErrorAction SilentlyContinue).ImagePath
  if ($p) { $p -replace '^\\SystemRoot', $env:SystemRoot -replace '^\\\?\?\\' -replace '^System32', $sys }
}

function SameFile($a, $b) { $a -and $b -and (Test-Path $a) -and (Test-Path $b) -and (Get-FileHash $a).Hash -eq (Get-FileHash $b).Hash }

function InstallDriver($dir, $name, $hwid) {
  $ok = Pnp '/add-driver', "`"$dir\$name.inf`"", '/install'
  if ($hwid -and -not (SameFile (Running $name) "$dir\$name.sys")) {   # Windows kept another version: force this one
    $ok = Pnp @('update', "`"$dir\$name.inf`"", "`"$hwid`"") $devcon
  }
  return $ok -and (SameFile (Running $name) "$dir\$name.sys")
}

# SpesWwan before v0.6 holds on to SpesWifi: with it running, the old SpesWifi stays loaded over the update and crashes (0x7E)
function MobileData([bool]$on) {
  $d = Get-PnpDevice -ErrorAction SilentlyContinue | Where-Object InstanceId -match $wwanId | Select-Object -First 1
  if ($d) { Pnp $(if ($on) { '/enable-device' } else { '/disable-device' }), "`"$($d.InstanceId)`"" | Out-Null }
}

function StoreInfs($name) {   # all versions of one of our drivers that Windows has
  Get-ChildItem "$env:SystemRoot\INF\oem*.inf" | Where-Object { Select-String -Path $_ -Pattern "^\s*CatalogFile\s*=\s*$name\.cat" -Quiet }
}

function PutFile($from, $name) {   # a DLL in use can be renamed, not overwritten
  $to = "$sys\$name"
  if (Test-Path $to) {
    Remove-Item "$to.old-*" -Force -ErrorAction SilentlyContinue
    if ($from -and (Get-FileHash $to).Hash -eq (Get-FileHash $from).Hash) { return }
    Move-Item $to "$to.old-$(Get-Date -f HHmmssfff)" -Force -ErrorAction Stop
  }
  if ($from) { Copy-Item $from $to -ErrorAction Stop }
}

function GpuClassKey {
  $d = Get-PnpDevice -PresentOnly | Where-Object InstanceId -match '^ACPI\\(SPSG|TPZG)0610' | Select-Object -First 1
  if ($d) { 'HKLM:\SYSTEM\CurrentControlSet\Control\Class\' + (Get-PnpDeviceProperty -InstanceId $d.InstanceId -KeyName DEVPKEY_Device_Driver).Data }
}

if ($Undo) {
  Say '==== undo graphics'
  if (-not (Test-Path "$bak\state.json")) { Say 'Nothing to undo: no backup found.'; exit 1 }
  $st = Get-Content "$bak\state.json" -Raw | ConvertFrom-Json
  foreach ($n in $dlls) {
    try { PutFile $(if (Test-Path "$bak\files\$n") { "$bak\files\$n" }) $n } catch { Say "  ${n}: $_" }
  }
  Remove-ItemProperty $vk -Name "$sys\spesgpu_icd.json" -ErrorAction SilentlyContinue
  Remove-Item $gpu -Recurse -Force -ErrorAction SilentlyContinue
  if (Test-Path "$bak\gpu.reg") { reg.exe import "$bak\gpu.reg" 2>&1 | Out-Null }
  if (-not $st.OpenGL) {
    $k = GpuClassKey
    if ($k) { 'OpenGLDriverName', 'OpenGLVersion', 'OpenGLFlags' | ForEach-Object { Remove-ItemProperty $k -Name $_ -ErrorAction SilentlyContinue } }
  }
  # from the driver store, not from the devices: without the GPU in the menu its device is not there
  $devcon = "$bak\devcon.exe"
  MobileData $false
  foreach ($d in $st.Drivers) {
    $new = @(StoreInfs $d.Name | Where-Object Name -notin $d.Infs)
    if ($new -and (Test-Path "$bak\drivers\$($d.Name)")) {
      Say "Driver $($d.Name): back to the one before"
      foreach ($i in $new) { Pnp '/delete-driver', $i.Name, '/uninstall', '/force' | Out-Null }
      if (-not (InstallDriver "$bak\drivers\$($d.Name)" $d.Name $(if (Device $d.Name) { $d.HwId }))) { Say '  after the restart' }
    }
  }
  MobileData $true
  Rename-Item $bak "graphics-backup-undone-$(Get-Date -f yyyyMMdd-HHmmss)"
  Write-VolumeCache -DriveLetter C
  Say 'The graphics setup from before is back. Restart Windows now.'
  exit 0
}

Say '==== graphics for all apps'
foreach ($n in $dlls) { if (-not (Test-Path "$src\files\$n")) { Say "files\$n is missing next to this script, nothing was changed."; exit 1 } }
if (-not (Test-Path "$src\drivers\SpesGpuW\SpesGpuW.inf")) { Say 'drivers\SpesGpuW is missing next to this script, nothing was changed.'; exit 1 }

$devcon = "$src\drivers\SpesGpuW\devcon.exe"
$use = @(foreach ($n in $drivers) {
  $dev = Device $n
  if ($dev -and (Test-Path "$src\drivers\$n\$n.inf")) { [pscustomobject]@{ Name = $n; HwId = $dev.HardwareID[0]; Infs = @((StoreInfs $n).Name) } }
})
if ('SpesGpuW' -notin $use.Name) { Say 'The GPU driver is not running (Windows without GPU?), nothing was changed.'; exit 1 }

if (-not (Test-Path "$bak\state.json")) {
  Say 'Saving what is there now'
  New-Item -ItemType Directory -Force "$bak\files", "$bak\drivers" | Out-Null
  foreach ($n in $dlls) { if (Test-Path "$sys\$n") { Copy-Item "$sys\$n" "$bak\files\" } }
  if (Test-Path $gpu) { reg.exe export 'HKLM\SOFTWARE\Spes\Gpu' "$bak\gpu.reg" /y 2>&1 | Out-Null }
  foreach ($d in $use) {
    $run = Running $d.Name
    $pkg = Get-ChildItem "$sys\DriverStore\FileRepository\$($d.Name).inf_*\$($d.Name).sys" | Where-Object { SameFile $_.FullName $run } | Select-Object -First 1
    if (-not $pkg) { Say "Saving driver $($d.Name) failed (its package was not found), nothing was changed."; exit 1 }
    Remove-Item "$bak\drivers\$($d.Name)" -Recurse -Force -ErrorAction SilentlyContinue
    Copy-Item $pkg.DirectoryName "$bak\drivers\$($d.Name)" -Recurse
    if (-not (SameFile "$bak\drivers\$($d.Name)\$($d.Name).sys" $run)) { Say "Saving driver $($d.Name) failed, nothing was changed."; exit 1 }
  }
  Copy-Item $devcon $bak
  $k = GpuClassKey
  $gl = [bool]($k -and (Get-ItemProperty $k -Name OpenGLDriverName -ErrorAction SilentlyContinue))
  @{ OpenGL = $gl; Drivers = $use } | ConvertTo-Json -Depth 4 | Set-Content "$bak\state.json" -Encoding utf8   # last: marks the backup as complete
  Write-VolumeCache -DriveLetter C   # a crash later must not cost the backup
}

Say 'Direct3D, OpenGL and Vulkan files'
try { foreach ($n in $dlls) { PutFile "$src\files\$n" $n } } catch { Say "Copying failed: $_  Run undo-graphics.cmd."; exit 1 }
New-Item $gpu -Force:(-not (Test-Path $gpu)) -ErrorAction SilentlyContinue | Out-Null
foreach ($v in 'UmdAllowList', 'UmdDwmOnly') { Remove-ItemProperty $gpu -Name $v -ErrorAction SilentlyContinue }   # every app
# D3D11Ddi: 0 = Direct3D 10 interface only, no video; 1 = Direct3D 11.1 interface for all apps but the desktop (dwm.exe); 2 = also there
foreach ($v in @{ UmdEnable = 1; WglEnable = 1; VkEnable = 1; D3D11Ddi = 1 }.GetEnumerator()) {
  New-ItemProperty $gpu -Name $v.Key -Value $v.Value -PropertyType DWord -Force | Out-Null
}
if (-not (Test-Path $vk)) { New-Item $vk -Force | Out-Null }
New-ItemProperty $vk -Name "$sys\spesgpu_icd.json" -Value 0 -PropertyType DWord -Force | Out-Null

foreach ($c in Get-ChildItem "$src\drivers\*\*.cer" | Sort-Object { (Get-FileHash $_).Hash } -Unique) {
  foreach ($s in 'Root', 'TrustedPublisher') { certutil.exe -addstore -f $s $c.FullName | Out-Null }
}
$bad = @()
MobileData $false
foreach ($d in $use) {
  Say "Driver $($d.Name)$(if ($d.Name -eq 'SpesGpuW') { ': the screen may go black for a moment' })"
  if (-not (InstallDriver "$src\drivers\$($d.Name)" $d.Name $d.HwId)) { $bad += $d.Name }
  if ($d.Name -eq 'SpesWwan') { MobileData $true }
}
MobileData $true
# after the driver: its installation may have made a new key. Windows reads these values only when the adapter starts
$k = GpuClassKey
if ($k) {
  New-ItemProperty $k -Name OpenGLDriverName -PropertyType MultiString -Value 'spesgpu_wgl.dll' -Force | Out-Null
  New-ItemProperty $k -Name OpenGLVersion -PropertyType DWord -Value 1 -Force | Out-Null
  New-ItemProperty $k -Name OpenGLFlags -PropertyType DWord -Value 1 -Force | Out-Null
} else { $bad += 'OpenGL registration' }
Write-VolumeCache -DriveLetter C
if ($bad) { Say "Not finished: $($bad -join ', '). See $log" }
Say 'Done. Restart Windows now. If something is broken: undo-graphics.cmd (black screen: pick "Windows without GPU" in the menu first).'
exit [int][bool]$bad
