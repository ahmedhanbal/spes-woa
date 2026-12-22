<#
  Build Windows 11 ARM64 images for the esp and win partitions on the phone's own storage. Run elevated. Touches only
  files on the PC: write the result with write-ufs.sh.
    build-ufs.ps1 -Gpt <folder> -Out <folder> -Iso E:\ -Drivers <folder> -Hives <folder> [-Extra <folder>]
  <Gpt>: primary.bin and backup.bin, the phone's partition table as made by gpt.py image. The images are built in a virtual
  disk with the same table (4096-byte sectors), so the boot entry names the right disk and partitions.
  <Drivers> holds SpesTouch\ and SpesControl\, <Hives> SYSTEM and SOFTWARE edited with hive.py internal, <Extra> goes to C:\spes\install.
#>
param([Parameter(Mandatory)][string]$Gpt, [Parameter(Mandatory)][string]$Out, [string]$Iso = 'E:\',
      [Parameter(Mandatory)][string]$Drivers, [Parameter(Mandatory)][string]$Hives, [string]$Extra, [int]$Index = 2)
$ErrorActionPreference = 'Stop'
New-Item -ItemType Directory -Force $Out | Out-Null
Start-Transcript -Path "$Out\build-ufs.log" -Force | Out-Null
$vhd = "$Out\spes-ufs.vhdx"; $mounted = $false
. "$PSScriptRoot\..\winusb\image-common.ps1"
function Entry([byte[]]$g, [string]$name) {
    for ($i = 8192; $i -lt 8192 + 4096; $i += 128) {
        if ([Text.Encoding]::Unicode.GetString($g, $i + 56, 72).TrimEnd([char]0) -eq $name) {
            $a = [BitConverter]::ToInt64($g, $i + 32); $z = [BitConverter]::ToInt64($g, $i + 40)
            return @{ Offset = $a * 4096; Size = ($z - $a + 1) * 4096; Guid = [guid][byte[]]$g[($i + 16)..($i + 31)] }
        }
    }
    throw "no partition $name in the table"
}
try {
    $wim = Join-Path $Iso 'sources\install.esd'
    if (-not (Test-Path $wim)) { $wim = Join-Path $Iso 'sources\install.wim' }
    $img = Test-Source $wim $Index $Drivers $Hives
    $head = [IO.File]::ReadAllBytes("$Gpt\primary.bin"); $tail = [IO.File]::ReadAllBytes("$Gpt\backup.bin")
    if ($head.Length -ne 24576 -or $tail.Length -ne 20480) { throw 'unexpected partition table size' }
    $size = ([BitConverter]::ToInt64($head, 4096 + 32) + 1) * 4096          # the backup header is the last sector
    $e = Entry $head 'esp'; $n = Entry $head 'win'

    "STEP 1/4 virtual disk of $($size / 1MB) MB with the phone's partition table"
    if (Test-Path $vhd) { Dismount-DiskImage -ImagePath $vhd -ErrorAction SilentlyContinue | Out-Null; Remove-Item -Force $vhd }
    [Vhd]::Create4K($vhd, $size)
    $no = (Mount-DiskImage -ImagePath $vhd -NoDriveLetter -PassThru | Get-DiskImage).Number; $mounted = $true
    $d = Get-Disk -Number $no
    if ($d.BusType -ne 'File Backed Virtual' -or $d.LogicalSectorSize -ne 4096 -or $d.Size -ne $size) { throw "unexpected disk: $($d.BusType) $($d.LogicalSectorSize) $($d.Size)" }
    [Raw]::Put($no, $size - 20480, $tail); [Raw]::Put($no, 0, $head)
    Update-Disk -Number $no; Start-Sleep 3
    $parts = foreach ($x in $e, $n) {
        $p = @(Get-Partition -DiskNumber $no | Where-Object { $_.Offset -eq $x.Offset -and $_.Size -eq $x.Size })
        if ($p.Count -ne 1 -or [guid]$p[0].Guid -ne $x.Guid) { throw "partition at $($x.Offset) not found" }
        $p[0]
    }
    Format-Volume -Partition $parts[0] -FileSystem FAT32 -NewFileSystemLabel 'SPESBOOT' -Confirm:$false | Out-Null
    Format-Volume -Partition $parts[1] -FileSystem NTFS -NewFileSystemLabel 'SPESWIN' -Confirm:$false | Out-Null
    $s = Letter $no $parts[0].PartitionNumber; $w = Letter $no $parts[1].PartitionNumber

    "STEP 2/4 $($img.ImageName) (compressed) to $w"
    Install-Files $wim $Index $w $s $Drivers $Hives
    if ($Extra) { New-Item -ItemType Directory -Force "$w\spes\install" | Out-Null; Copy-Item -Recurse -Force "$Extra\*" "$w\spes\install" }
    Remove-SpBcd $w
    'STEP 3/4 boot entry'
    New-BootStore $s $w
    foreach ($x in $s, $w) { Write-VolumeCache -DriveLetter $x[0] }
    Get-Volume -DriveLetter $s[0], $w[0] | Format-Table DriveLetter, FileSystemLabel, FileSystem, AllocationUnitSize, Size, SizeRemaining
    Dismount-DiskImage -ImagePath $vhd | Out-Null; $mounted = $false

    'STEP 4/4 export'
    $no = (Mount-DiskImage -ImagePath $vhd -Access ReadOnly -NoDriveLetter -PassThru | Get-DiskImage).Number; $mounted = $true
    "$([Raw]::Export($no, $e.Offset, $e.Size, "$Out\esp.img"))  esp" | Tee-Object -Variable h1
    "$([Raw]::Export($no, $n.Offset, $n.Size, "$Out\win.img"))  win" | Tee-Object -Variable h2
    [IO.File]::WriteAllText("$Out\SHA256", (@($h1, $h2 | ForEach-Object { $_ }) -join "`n") + "`n")
    'RESULT: OK'
} catch {
    "RESULT: FAILED: $_"
    $_.ScriptStackTrace
} finally {
    if ($mounted) { Dismount-DiskImage -ImagePath $vhd -ErrorAction SilentlyContinue | Out-Null }
    Stop-Transcript | Out-Null
}
