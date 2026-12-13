<#
  Build a bootable full Windows 11 ARM64 USB drive for spes. ERASES the drive. Run elevated.
    build-usb.ps1 -Serial <disk serial> -SizeGB <whole GB> -Iso E:\ -Drivers <folder with SpesTouch\>
  Only a USB disk that matches both serial and size is touched. 24H2 (26100) and later do not boot on this SoC.
  Windows keeps the phone's internal storage offline (SanPolicy 4).
#>
param([Parameter(Mandatory)][string]$Serial, [Parameter(Mandatory)][int]$SizeGB, [string]$Iso = 'E:\',
      [Parameter(Mandatory)][string]$Drivers, [int]$Index = 2, [string]$Log = "$PSScriptRoot\build-usb.log")
$ErrorActionPreference = 'Stop'
Start-Transcript -Path $Log -Force | Out-Null
$hives = @()
function Run($exe) { & $exe @args; if ($LASTEXITCODE) { throw "$exe failed with exit code $LASTEXITCODE" } }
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
    "STEP 1/6 erase and partition disk $($disk.Number): $($disk.FriendlyName)"
    if ($disk.PartitionStyle -ne 'RAW') { Clear-Disk -Number $disk.Number -RemoveData -RemoveOEM -Confirm:$false }
    if ((Get-Disk -Number $disk.Number).PartitionStyle -eq 'RAW') { Initialize-Disk -Number $disk.Number -PartitionStyle GPT }
    else { Set-Disk -Number $disk.Number -PartitionStyle GPT }
    $sys = New-Partition -DiskNumber $disk.Number -Size 260MB -AssignDriveLetter
    Format-Volume -Partition $sys -FileSystem FAT32 -NewFileSystemLabel 'SPESBOOT' -Confirm:$false | Out-Null
    $win = New-Partition -DiskNumber $disk.Number -UseMaximumSize -AssignDriveLetter
    Format-Volume -Partition $win -FileSystem NTFS -NewFileSystemLabel 'SPESWIN' -Confirm:$false | Out-Null
    $s = "$($sys.DriveLetter):"; $w = "$($win.DriveLetter):"
    "STEP 2/6 apply $($img.ImageName) (compressed) to $w"
    Run dism.exe /English /Apply-Image "/ImageFile:$wim" "/Index:$Index" "/ApplyDir:$w\" /Compact /CheckIntegrity

    'STEP 3/6 settings'
    Run reg.exe load HKLM\SPESSYS "$w\Windows\System32\config\SYSTEM"; $hives += 'HKLM\SPESSYS'
    $c = 'HKLM\SPESSYS\ControlSet001'
    Run reg.exe add "$c\Services\partmgr\Parameters" /v SanPolicy /t REG_DWORD /d 4 /f          # internal disks stay offline
    Run reg.exe add "$c\Control" /v PortableOperatingSystem /t REG_DWORD /d 1 /f
    Run reg.exe add "$c\Control" /v BootDriverFlags /t REG_DWORD /d 0x14 /f                        # load the USB stack at boot
    Run reg.exe add "$c\Control\BitLocker" /v PreventDeviceEncryption /t REG_DWORD /d 1 /f
    Run reg.exe add "$c\Control\CrashControl" /v AutoReboot /t REG_DWORD /d 0 /f                   # keep the blue screen
    Run reg.exe add "$c\Control\Session Manager\Power" /v HiberbootEnabled /t REG_DWORD /d 0 /f
    Run reg.exe add "$c\Control\Session Manager\Memory Management" /v PagingFiles /t REG_MULTI_SZ /d 'C:\pagefile.sys 1024 1024' /f
    Run reg.exe load HKLM\SPESSOFT "$w\Windows\System32\config\SOFTWARE"; $hives += 'HKLM\SPESSOFT'
    Run reg.exe add 'HKLM\SPESSOFT\Microsoft\Windows\CurrentVersion\ReserveManager' /v ShippedWithReserves /t REG_DWORD /d 0 /f
    Run reg.exe add 'HKLM\SPESSOFT\Microsoft\Windows\CurrentVersion\OOBE' /v BypassNRO /t REG_DWORD /d 1 /f
    [gc]::Collect()
    foreach ($h in $hives) { Run reg.exe unload $h }
    $hives = @()

    'STEP 4/6 touch driver and first-start script'
    New-Item -ItemType Directory -Force "$w\spes", "$w\Windows\Panther" | Out-Null
    Copy-Item -Recurse -Force "$Drivers\SpesTouch" "$w\spes\"
    Copy-Item -Force "$PSScriptRoot\setup.cmd" "$w\spes\"
    Copy-Item -Force "$PSScriptRoot\unattend.xml" "$w\Windows\Panther\unattend.xml"

    'STEP 5/6 boot files'
    Run bcdboot.exe "$w\Windows" /s $s /f UEFI
    $bcd = "$s\EFI\Microsoft\Boot\BCD"
    Run bcdedit.exe /store $bcd /set '{default}' testsigning on
    Run bcdedit.exe /store $bcd /set '{default}' nocrashautoreboot yes
    Run bcdedit.exe /store $bcd /set '{default}' recoveryenabled no
    Run bcdedit.exe /store $bcd /set '{default}' sos yes
    Run bcdedit.exe /store $bcd /enum all
    if (-not (Test-Path "$s\EFI\BOOT\BOOTAA64.EFI")) { throw 'BOOTAA64.EFI is missing' }

    'STEP 6/6 flush'
    Write-VolumeCache -DriveLetter $sys.DriveLetter; Write-VolumeCache -DriveLetter $win.DriveLetter
    Get-Volume -DriveLetter $sys.DriveLetter, $win.DriveLetter | Format-Table DriveLetter, FileSystemLabel, FileSystem, SizeRemaining, Size
    'RESULT: OK'
} catch {
    "RESULT: FAILED: $_"
    $_.ScriptStackTrace
} finally {
    [gc]::Collect()
    foreach ($h in $hives) { & reg.exe unload $h }
    Stop-Transcript | Out-Null
}
