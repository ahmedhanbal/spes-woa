# Called by 8-apps.cmd as administrator: the Microsoft Store (not in this Windows image), then the pages of the apps in it
$ErrorActionPreference = 'Continue'
Start-Service w32time -ErrorAction SilentlyContinue
& w32tm.exe /resync /force | Out-Null
"Clock: $(Get-Date)"
if ((Get-Date).Year -lt 2026) { 'The date is wrong, downloads will fail. Set it in Settings > Time & language, then run this again.'; Start-Sleep 30; exit 1 }
if (-not (Get-AppxPackage Microsoft.WindowsStore)) {
    'Installing the Microsoft Store, this takes a few minutes...'
    Start-Process wsreset.exe -ArgumentList '-i' -WindowStyle Hidden
    for ($i = 0; $i -lt 90 -and -not (Get-AppxPackage Microsoft.WindowsStore); $i++) { Start-Sleep 10 }
}
if (-not (Get-AppxPackage Microsoft.WindowsStore)) { 'The Store is not there yet. Keep Wi-Fi on and run this again later.'; Start-Sleep 30; exit 1 }
'The Store is installed. Tap Get or Install on each page that opens.'
Start-Sleep 5
foreach ($id in '9MZ95KL8MR0L', '9WZDNCRFJBBG') {        # Snipping Tool, Camera
    Start-Process explorer.exe "ms-windows-store://pdp/?ProductId=$id"
    Start-Sleep 25
}
