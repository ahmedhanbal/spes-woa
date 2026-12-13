<#
  Build a bootable full Windows 11 ARM64 USB drive for spes. ERASES the drive. Run elevated.
    build-usb.ps1 -Serial <disk serial> -SizeGB <whole GB> -Iso E:\ -Drivers <folder with SpesTouch\> -Hives <folder>
  <Hives> holds SYSTEM and SOFTWARE from the same image, edited with tools/winpe/hive.py usb (reg load refuses the
  hives on the USB drive: "The filename or extension is too long"). -Resume keeps an already applied image; after an
  interrupted or failed first start, <Hives> must then hold all hives of the image (SAM, SECURITY, DEFAULT, DRIVERS,
  COMPONENTS, BBI, ELAM too: they are tied to each other) so that setup starts again from the beginning.
  Only a USB disk that matches both serial and size is touched. 24H2 (26100) and later do not boot on this SoC.
  Windows keeps the phone's internal storage offline (SanPolicy 4).
#>
param([Parameter(Mandatory)][string]$Serial, [Parameter(Mandatory)][int]$SizeGB, [string]$Iso = 'E:\',
      [Parameter(Mandatory)][string]$Drivers, [Parameter(Mandatory)][string]$Hives, [switch]$Resume, [int]$Index = 2, [string]$Log = "$PSScriptRoot\build-usb.log")
$ErrorActionPreference = 'Stop'
Start-Transcript -Path $Log -Force | Out-Null
function Run($exe) { & $exe @args; if ($LASTEXITCODE) { throw "$exe failed with exit code $LASTEXITCODE" } }
# Sysprep stops in specialize ("could not configure Windows to run on this computer's hardware", BCD c0000452)
# unless the boot partition has the EFI system partition type.
$esp = '{c12a7328-f81f-11d2-ba4b-00a0c93ec93b}'; $basic = '{ebd0a0a2-b9e5-4433-87c0-68b6b72699c7}'
function SetType($n, $type) {
    Set-Partition -DiskNumber $disk.Number -PartitionNumber $n -GptType $type
    $now = (Get-Partition -DiskNumber $disk.Number -PartitionNumber $n).GptType
    if ($now -ne $type) { throw "partition $n has type $now, wanted $type" }
}
try {
    $disk = @(Get-Disk | Where-Object { $_.BusType -eq 'USB' -and $_.SerialNumber.Trim() -eq $Serial -and [math]::Floor($_.Size / 1GB) -eq $SizeGB })
    if ($disk.Count -ne 1) { throw "expected exactly one matching USB disk, found $($disk.Count)" }
    $disk = $disk[0]
    if ($disk.IsBoot -or $disk.IsSystem) { throw 'this is a system disk' }
    $wim = Join-Path $Iso 'sources\install.esd'
    if (-not (Test-Path $wim)) { $wim = Join-Path $Iso 'sources\install.wim' }
    $img = Get-WindowsImage -ImagePath $wim -Index $Index
    if ($img.Architecture -ne 12 -or $img.Build -notin 22621, 22631) { throw "need ARM64 22621/22631, got arch $($img.Architecture) build $($img.Build)" }
    foreach ($f in 'SpesTouch.inf', 'SpesTouch.sys', 'spestouch.cat', 'devcon.exe', 'spes-woa-test.cer') {
        if (-not (Test-Path "$Drivers\SpesTouch\$f")) { throw "missing $f" }
    }
    foreach ($f in 'SYSTEM', 'SOFTWARE') { if (-not (Test-Path "$Hives\$f")) { throw "missing hive $f" } }
    if ($Resume) {
        $vol = Get-Partition -DiskNumber $disk.Number | Where-Object DriveLetter
        $sys = $vol | Where-Object { (Get-Volume -Partition $_).FileSystemLabel -eq 'SPESBOOT' }
        $win = $vol | Where-Object { (Get-Volume -Partition $_).FileSystemLabel -eq 'SPESWIN' }
        if (-not $sys -or -not $win -or -not (Test-Path "$($win.DriveLetter):\Windows\System32\ntoskrnl.exe")) { throw 'nothing to resume' }
        $s = "$($sys.DriveLetter):"; $w = "$($win.DriveLetter):"
        "RESUME with $s (boot) and $w (Windows)"
    } else {
    "STEP 1/6 erase and partition disk $($disk.Number): $($disk.FriendlyName)"
    if ($disk.PartitionStyle -ne 'RAW') { Clear-Disk -Number $disk.Number -RemoveData -RemoveOEM -Confirm:$false }
    if ((Get-Disk -Number $disk.Number).PartitionStyle -eq 'RAW') { Initialize-Disk -Number $disk.Number -PartitionStyle GPT }
    else { Set-Disk -Number $disk.Number -PartitionStyle GPT }
    $sys = New-Partition -DiskNumber $disk.Number -Size 260MB -AssignDriveLetter
    Format-Volume -Partition $sys -FileSystem FAT32 -NewFileSystemLabel 'SPESBOOT' -Confirm:$false | Out-Null
    $win = New-Partition -DiskNumber $disk.Number -UseMaximumSize -AssignDriveLetter
    Format-Volume -Partition $win -FileSystem NTFS -NewFileSystemLabel 'SPESWIN' -Confirm:$false | Out-Null
    $s = "$($sys.DriveLetter):"; $w = "$($win.DriveLetter):"
    SetType $sys.PartitionNumber $esp; SetType $sys.PartitionNumber $basic      # fail now, not after the long copy
    $sys = Get-Partition -DiskNumber $disk.Number -PartitionNumber $sys.PartitionNumber
    if (-not $sys.DriveLetter -or $sys.DriveLetter -eq "`0") {
        $sys | Add-PartitionAccessPath -AssignDriveLetter
        $sys = Get-Partition -DiskNumber $disk.Number -PartitionNumber $sys.PartitionNumber
    }
    $s = "$($sys.DriveLetter):"
    "STEP 2/6 apply $($img.ImageName) (compressed) to $w"
    Run dism.exe /English /Apply-Image "/ImageFile:$wim" "/Index:$Index" "/ApplyDir:$w\" /Compact /CheckIntegrity
    }

    'STEP 3/6 settings'
    if ($Resume) {
        foreach ($f in 'SAM', 'SECURITY', 'DEFAULT', 'DRIVERS', 'COMPONENTS') { if (-not (Test-Path "$Hives\$f")) { throw "missing hive $f" } }
        Remove-Item -Recurse -Force "$w\Windows\Panther" -ErrorAction SilentlyContinue        # setup's progress and logs
        Get-ChildItem -Force "$w\Windows\System32\config" -File | Where-Object Name -match '\.(LOG[12]?|blf|regtrans-ms)$' | Remove-Item -Force
    }
    foreach ($f in (Get-ChildItem $Hives -File).Name) {
        $to = "$w\Windows\System32\config\$f"
        Copy-Item -Force "$Hives\$f" $to                        # overwrites the contents, keeps the file's permissions
        if ((Get-FileHash $to).Hash -ne (Get-FileHash "$Hives\$f").Hash) { throw "hive $f was not copied correctly" }
        Remove-Item -Force "$to.LOG1", "$to.LOG2" -ErrorAction SilentlyContinue
    }

    'STEP 4/6 touch driver and first-start script'
    New-Item -ItemType Directory -Force "$w\spes", "$w\Windows\Panther" | Out-Null
    Copy-Item -Recurse -Force "$Drivers\SpesTouch" "$w\spes\"
    Copy-Item -Force "$PSScriptRoot\setup.cmd" "$w\spes\"
    Copy-Item -Force "$PSScriptRoot\unattend.xml" "$w\Windows\Panther\unattend.xml"

    'STEP 5/6 boot files'
    # bcdboot of an x64 host fails for an ARM64 image (193, bad exe format): copy the files and make the BCD here
    $ms = "$s\EFI\Microsoft\Boot"
    New-Item -ItemType Directory -Force $ms, "$s\EFI\BOOT" | Out-Null
    Copy-Item -Recurse -Force "$w\Windows\Boot\EFI\*" $ms
    foreach ($d in 'Fonts', 'Resources') { Copy-Item -Recurse -Force "$w\Windows\Boot\$d" $ms }
    Copy-Item -Force "$w\Windows\Boot\EFI\bootmgfw.efi" "$s\EFI\BOOT\BOOTAA64.EFI"
    $bcd = Join-Path $env:TEMP 'spes-bcd'
    Remove-Item "$bcd*" -Force -ErrorAction SilentlyContinue
    Run bcdedit.exe /createstore $bcd
    Run bcdedit.exe /store $bcd /create '{bootmgr}' /d 'Windows Boot Manager'
    Run bcdedit.exe /store $bcd /set '{bootmgr}' device "partition=$s"
    Run bcdedit.exe /store $bcd /set '{bootmgr}' path '\EFI\Microsoft\Boot\bootmgfw.efi'
    $made = (& bcdedit.exe /store $bcd /create /d 'Windows 11 on spes' /application osloader) -join ' '
    if ($made -notmatch '\{[0-9a-f-]{36}\}') { throw "no boot entry: $made" }
    $id = $Matches[0]
    foreach ($e in @(@('device', "partition=$w"), @('osdevice', "partition=$w"), @('path', '\Windows\system32\winload.efi'),
                     @('systemroot', '\Windows'), @('locale', 'en-US'), @('nx', 'OptIn'), @('testsigning', 'on'),
                     @('nocrashautoreboot', 'yes'), @('recoveryenabled', 'no'), @('sos', 'yes'))) {
        Run bcdedit.exe /store $bcd /set $id $e[0] $e[1]
    }
    Run bcdedit.exe /store $bcd /default $id
    Run bcdedit.exe /store $bcd /displayorder $id
    Run bcdedit.exe /store $bcd /timeout 0
    Run bcdedit.exe /store $bcd /enum all
    Copy-Item -Force $bcd "$ms\BCD"
    if ((Get-FileHash $bcd).Hash -ne (Get-FileHash "$ms\BCD").Hash) { throw 'BCD was not copied correctly' }
    if (-not (Test-Path "$s\EFI\BOOT\BOOTAA64.EFI")) { throw 'BOOTAA64.EFI is missing' }

    'STEP 6/6 flush'
    Write-VolumeCache -DriveLetter $sys.DriveLetter; Write-VolumeCache -DriveLetter $win.DriveLetter
    Get-Volume -DriveLetter $sys.DriveLetter, $win.DriveLetter | Format-Table DriveLetter, FileSystemLabel, FileSystem, SizeRemaining, Size
    SetType $sys.PartitionNumber $esp
    Get-Partition -DiskNumber $disk.Number | Format-Table PartitionNumber, DriveLetter, Type, GptType, Size
    'RESULT: OK'
} catch {
    "RESULT: FAILED: $_"
    $_.ScriptStackTrace
} finally {
    Stop-Transcript | Out-Null
}
