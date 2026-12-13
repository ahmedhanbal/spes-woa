<#
  Build a bootable full Windows 11 ARM64 USB drive for spes. ERASES the drive. Run elevated.
    build-usb.ps1 -Serial <disk serial> -SizeGB <whole GB> -Image <master.vhdx> -Iso E:\ -Drivers <folder> -Hives <folder>

  1. Master image: if <master.vhdx> does not exist, Windows is applied to it on the PC's own drive (fast).
     <Drivers> holds SpesTouch\ (CI artifact). <Hives> holds SYSTEM and SOFTWARE of the same image, edited with
     tools/winpe/hive.py usb.
  2. The master is written to the USB drive, only blocks that differ, then read back. Run the script again to bring a
     drive back to the clean state, e.g. after an interrupted first start: setup cannot be repaired half way.
  Only a USB disk that matches both serial and size is touched. 24H2 (26100) and later do not boot on this SoC.
  Windows keeps the phone's internal storage offline (SanPolicy 4).
#>
param([Parameter(Mandatory)][string]$Serial, [Parameter(Mandatory)][int]$SizeGB, [Parameter(Mandatory)][string]$Image,
      [string]$Iso = 'E:\', [string]$Drivers, [string]$Hives, [int]$Index = 2, [string]$Log = "$PSScriptRoot\build-usb.log")
$ErrorActionPreference = 'Stop'
Start-Transcript -Path $Log -Force | Out-Null
$mounted = $false; $building = $false
# Sysprep stops in specialize ("could not configure Windows to run on this computer's hardware", BCD c0000452)
# unless the boot partition has the EFI system partition type.
$esp = '{c12a7328-f81f-11d2-ba4b-00a0c93ec93b}'

. "$PSScriptRoot\image-common.ps1"

try {
    $usb = @(Get-Disk | Where-Object { $_.BusType -eq 'USB' -and $_.SerialNumber.Trim() -eq $Serial -and [math]::Floor($_.Size / 1GB) -eq $SizeGB })
    if ($usb.Count -ne 1) { throw "expected exactly one matching USB disk, found $($usb.Count)" }
    $usb = $usb[0]
    if ($usb.IsBoot -or $usb.IsSystem) { throw 'this is a system disk' }

    if (-not (Test-Path $Image)) {
        $wim = Join-Path $Iso 'sources\install.esd'
        if (-not (Test-Path $wim)) { $wim = Join-Path $Iso 'sources\install.wim' }
        $img = Test-Source $wim $Index $Drivers $Hives
        "STEP 1/5 create the master image $Image"
        $building = $true
        DiskPart "create vdisk file=`"$Image`" maximum=$([math]::Floor($usb.Size / 1MB) - 1) type=expandable"
        $no = (Mount-DiskImage -ImagePath $Image -NoDriveLetter -PassThru | Get-DiskImage).Number; $mounted = $true
        Initialize-Disk -Number $no -PartitionStyle GPT
        Get-Partition -DiskNumber $no -ErrorAction SilentlyContinue | Remove-Partition -Confirm:$false          # the automatic MSR
        $a = New-Partition -DiskNumber $no -Size 260MB
        Format-Volume -Partition $a -FileSystem FAT32 -NewFileSystemLabel 'SPESBOOT' -Confirm:$false | Out-Null
        $b = New-Partition -DiskNumber $no -UseMaximumSize
        Format-Volume -Partition $b -FileSystem NTFS -NewFileSystemLabel 'SPESWIN' -Confirm:$false | Out-Null
        $s = Letter $no $a.PartitionNumber; $w = Letter $no $b.PartitionNumber
        "STEP 2/5 apply $($img.ImageName) (compressed) to $w"
        Install-Files $wim $Index $w $s $Drivers $Hives
        Write-VolumeCache -DriveLetter $s[0]; Write-VolumeCache -DriveLetter $w[0]
        Dismount-DiskImage -ImagePath $Image | Out-Null; $mounted = $false; $building = $false
    } else { "using the existing master image $Image" }

    # The specialize step that re-points the BCD is not needed (ours is made for this drive) and stops setup if it dislikes
    # anything about the store. Also repairs master images made before this was known.
    $no = (Mount-DiskImage -ImagePath $Image -NoDriveLetter -PassThru | Get-DiskImage).Number; $mounted = $true
    $w = Letter $no 2
    Remove-SpBcd $w
    Write-VolumeCache -DriveLetter $w[0]
    Dismount-DiskImage -ImagePath $Image | Out-Null; $mounted = $false

    "STEP 4/5 write to disk $($usb.Number): $($usb.FriendlyName)"
    $no = (Mount-DiskImage -ImagePath $Image -Access ReadOnly -NoDriveLetter -PassThru | Get-DiskImage).Number; $mounted = $true
    $size = (Get-Disk -Number $no).Size
    if ($size -gt $usb.Size) { throw 'the master image is larger than the USB drive' }
    if ($usb.PartitionStyle -ne 'RAW') { Clear-Disk -Number $usb.Number -RemoveData -RemoveOEM -Confirm:$false }
    $t0 = Get-Date
    $n = [Raw]::Sync($no, $usb.Number, 1MB, $size, $true)
    "wrote $([math]::Round($n / 1MB)) MB in $([math]::Round(((Get-Date) - $t0).TotalMinutes, 1)) min"
    $bad = [Raw]::Sync($no, $usb.Number, 1MB, $size, $false)
    if ($bad) { throw "$bad bytes read back wrong: the USB drive is not reliable" }
    $head = [Raw]::Head($no, 1MB)
    Dismount-DiskImage -ImagePath $Image | Out-Null; $mounted = $false       # same disk GUID: never both online
    [Raw]::PutHead($usb.Number, $head)
    Update-Disk -Number $usb.Number; Start-Sleep 3

    'STEP 5/5 boot entry on the USB drive'
    $s = Letter $usb.Number 1; $w = Letter $usb.Number 2
    if (-not (Test-Path "$w\Windows\System32\ntoskrnl.exe")) { throw "no Windows on $w" }
    New-BootStore $s $w
    Write-VolumeCache -DriveLetter $s[0]; Write-VolumeCache -DriveLetter $w[0]
    Set-Partition -DiskNumber $usb.Number -PartitionNumber 1 -GptType $esp
    if ((Get-Partition -DiskNumber $usb.Number -PartitionNumber 1).GptType -ne $esp) { throw 'the boot partition did not become an EFI system partition' }
    Get-Partition -DiskNumber $usb.Number | Format-Table PartitionNumber, DriveLetter, Type, Size
    'RESULT: OK'
} catch {
    "RESULT: FAILED: $_"
    $_.ScriptStackTrace
} finally {
    if ($mounted) { Dismount-DiskImage -ImagePath $Image -ErrorAction SilentlyContinue | Out-Null }
    if ($building) { Remove-Item -Force $Image -ErrorAction SilentlyContinue; 'unfinished master image removed' }
    Stop-Transcript | Out-Null
}
