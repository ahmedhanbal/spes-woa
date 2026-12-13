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

function Run($exe) { & $exe @args; if ($LASTEXITCODE) { throw "$exe failed with exit code $LASTEXITCODE" } }
function DiskPart([string[]]$Lines) {
    $f = New-TemporaryFile; $Lines | Set-Content -Encoding ascii $f
    $o = & diskpart.exe /s $f; $rc = $LASTEXITCODE; Remove-Item $f
    if ($rc) { $o; throw "diskpart failed with exit code $rc" }
}
function Letter($diskNo, $partNo) {
    $p = Get-Partition -DiskNumber $diskNo -PartitionNumber $partNo
    if (-not [char]::IsLetter([char]$p.DriveLetter)) {
        $p | Add-PartitionAccessPath -AssignDriveLetter; Start-Sleep 1
        $p = Get-Partition -DiskNumber $diskNo -PartitionNumber $partNo
    }
    if (-not [char]::IsLetter([char]$p.DriveLetter)) { throw "no drive letter for partition $partNo of disk $diskNo" }
    "$($p.DriveLetter):"
}

Add-Type -TypeDefinition @"
using System; using System.IO; using System.Runtime.InteropServices; using Microsoft.Win32.SafeHandles;
// bcdedit /createstore makes a store that sysprep and Windows reject as "not system store"; mark it like bcdboot does
public static class BcdStore {
  [DllImport("offreg.dll", CharSet = CharSet.Unicode)] static extern uint OROpenHive(string f, out IntPtr h);
  [DllImport("offreg.dll", CharSet = CharSet.Unicode)] static extern uint OROpenKey(IntPtr h, string k, out IntPtr r);
  [DllImport("offreg.dll", CharSet = CharSet.Unicode)] static extern uint ORSetValue(IntPtr k, string n, uint t, byte[] d, uint c);
  [DllImport("offreg.dll", CharSet = CharSet.Unicode)] static extern uint ORGetValue(IntPtr k, string s, string n, out uint t, byte[] d, ref uint c);
  [DllImport("offreg.dll", CharSet = CharSet.Unicode)] static extern uint ORSaveHive(IntPtr h, string f, uint major, uint minor);
  [DllImport("offreg.dll")] static extern uint ORCloseKey(IntPtr k);
  [DllImport("offreg.dll")] static extern uint ORCloseHive(IntPtr h);
  static void Ok(uint rc, string what) { if (rc != 0) throw new System.ComponentModel.Win32Exception((int)rc, what + ": error " + rc); }
  public static void MarkSystem(string from, string to) {
    IntPtr h, k; Ok(OROpenHive(from, out h), "OROpenHive"); Ok(OROpenKey(h, "Description", out k), "Description");
    var sz = System.Text.Encoding.Unicode.GetBytes("BCD00000000\0");
    Ok(ORSetValue(k, "KeyName", 1, sz, (uint)sz.Length), "KeyName");
    Ok(ORSetValue(k, "System", 4, BitConverter.GetBytes(1), 4), "System");
    Ok(ORSetValue(k, "TreatAsSystem", 4, BitConverter.GetBytes(1), 4), "TreatAsSystem");
    ORCloseKey(k); Ok(ORSaveHive(h, to, 6, 1), "ORSaveHive"); ORCloseHive(h);
  }
  public static uint SystemFlag(string f) {
    IntPtr h; Ok(OROpenHive(f, out h), "OROpenHive"); uint t, c = 4; var d = new byte[4];
    uint rc = ORGetValue(h, "Description", "System", out t, d, ref c); ORCloseHive(h); return rc == 0 ? BitConverter.ToUInt32(d, 0) : 0;
  }
}
public static class Raw {
  [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
  static extern SafeFileHandle CreateFile(string n, uint a, uint s, IntPtr sec, uint d, uint f, IntPtr t);
  public static FileStream Open(int disk, bool write) {
    var h = CreateFile(@"\\.\PhysicalDrive" + disk, write ? 0xC0000000u : 0x80000000u, 3, IntPtr.Zero, 3, write ? 0x80000000u : 0u, IntPtr.Zero);
    if (h.IsInvalid) throw new System.ComponentModel.Win32Exception(Marshal.GetLastWin32Error());
    return new FileStream(h, write ? FileAccess.ReadWrite : FileAccess.Read, 1);
  }
  static int Fill(FileStream s, long at, byte[] b, int n) {
    s.Position = at; int got = 0;
    while (got < n) { int r = s.Read(b, got, n - got); if (r <= 0) break; got += r; }
    return got;
  }
  static bool Same(byte[] a, byte[] b, int n) {
    int i = 0; for (; i + 8 <= n; i += 8) if (BitConverter.ToInt64(a, i) != BitConverter.ToInt64(b, i)) return false;
    for (; i < n; i++) if (a[i] != b[i]) return false; return true;
  }
  // everything from 'from' to 'size'; returns bytes written, or bytes that differ when fix is false
  public static long Sync(int src, int dst, long from, long size, bool fix) {
    const int B = 1 << 20; var a = new byte[B]; var b = new byte[B]; long n = 0, next = 0;
    using (var s = Open(src, false)) using (var d = Open(dst, fix)) {
      for (long at = from; at < size; at += B) {
        int len = (int)Math.Min(B, size - at);
        if (Fill(s, at, a, len) != len || Fill(d, at, b, len) != len) throw new IOException("short read at " + at);
        if (!Same(a, b, len)) { if (fix) { d.Position = at; d.Write(a, 0, len); } n += len; }
        if (at >= next) { Console.WriteLine((fix ? "write " : "check ") + at * 100 / size + "%  " + n / B + " MB"); next = at + size / 20; }
      }
    }
    return n;
  }
  public static byte[] Head(int disk, int n) { var b = new byte[n]; using (var s = Open(disk, false)) Fill(s, 0, b, n); return b; }
  public static void PutHead(int disk, byte[] b) { using (var d = Open(disk, true)) { d.Position = 0; d.Write(b, 0, b.Length); } }
}
"@

try {
    $usb = @(Get-Disk | Where-Object { $_.BusType -eq 'USB' -and $_.SerialNumber.Trim() -eq $Serial -and [math]::Floor($_.Size / 1GB) -eq $SizeGB })
    if ($usb.Count -ne 1) { throw "expected exactly one matching USB disk, found $($usb.Count)" }
    $usb = $usb[0]
    if ($usb.IsBoot -or $usb.IsSystem) { throw 'this is a system disk' }

    if (-not (Test-Path $Image)) {
        $wim = Join-Path $Iso 'sources\install.esd'
        if (-not (Test-Path $wim)) { $wim = Join-Path $Iso 'sources\install.wim' }
        $img = Get-WindowsImage -ImagePath $wim -Index $Index
        if ($img.Architecture -ne 12 -or $img.Build -notin 22621, 22631) { throw "need ARM64 22621/22631, got arch $($img.Architecture) build $($img.Build)" }
        foreach ($f in 'SpesTouch.inf', 'SpesTouch.sys', 'spestouch.cat', 'devcon.exe', 'spes-woa-test.cer') {
            if (-not (Test-Path "$Drivers\SpesTouch\$f")) { throw "missing $f" }
        }
        foreach ($f in 'SYSTEM', 'SOFTWARE') { if (-not (Test-Path "$Hives\$f")) { throw "missing hive $f" } }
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
        Run dism.exe /English /Quiet /Apply-Image "/ImageFile:$wim" "/Index:$Index" "/ApplyDir:$w\" /Compact /CheckIntegrity
        "STEP 3/5 settings, touch driver, first-start script, boot files"
        foreach ($f in 'SYSTEM', 'SOFTWARE') {
            $to = "$w\Windows\System32\config\$f"
            Copy-Item -Force "$Hives\$f" $to                    # overwrites the contents, keeps the file's permissions
            if ((Get-FileHash $to).Hash -ne (Get-FileHash "$Hives\$f").Hash) { throw "hive $f was not copied correctly" }
            Remove-Item -Force "$to.LOG1", "$to.LOG2" -ErrorAction SilentlyContinue
        }
        New-Item -ItemType Directory -Force "$w\spes", "$w\Windows\Panther", "$s\EFI\Microsoft\Boot", "$s\EFI\BOOT" | Out-Null
        Copy-Item -Recurse -Force "$Drivers\SpesTouch" "$w\spes\"
        Copy-Item -Force "$PSScriptRoot\setup.cmd" "$w\spes\"
        Copy-Item -Force "$PSScriptRoot\unattend.xml" "$w\Windows\Panther\unattend.xml"
        # bcdboot of an x64 host fails for an ARM64 image (193, bad exe format): copy the files, the BCD follows in step 5
        Copy-Item -Recurse -Force "$w\Windows\Boot\EFI\*" "$s\EFI\Microsoft\Boot"
        foreach ($d in 'Fonts', 'Resources') { Copy-Item -Recurse -Force "$w\Windows\Boot\$d" "$s\EFI\Microsoft\Boot" }
        Copy-Item -Force "$w\Windows\Boot\EFI\bootmgfw.efi" "$s\EFI\BOOT\BOOTAA64.EFI"
        Write-VolumeCache -DriveLetter $s[0]; Write-VolumeCache -DriveLetter $w[0]
        Dismount-DiskImage -ImagePath $Image | Out-Null; $mounted = $false; $building = $false
    } else { "using the existing master image $Image" }

    # The specialize step that re-points the BCD is not needed (ours is made for this drive) and stops setup if it dislikes
    # anything about the store. Also repairs master images made before this was known.
    $no = (Mount-DiskImage -ImagePath $Image -NoDriveLetter -PassThru | Get-DiskImage).Number; $mounted = $true
    $w = Letter $no 2
    $dir = "$w\Windows\System32\Sysprep\ActionFiles"; $tmp = Join-Path $env:TEMP 'spes-actions'
    $xml = [IO.File]::ReadAllText("$dir\Specialize.xml")
    if ($xml -match 'Sysprep-SpBcd') {
        $new = [regex]::Replace($xml, '(?s)<imaging\b[^>]*>(?:(?!</imaging>).)*?Microsoft-Windows-Sysprep-SpBcd(?:(?!</imaging>).)*</imaging>', '')
        if ($new -match 'SpBcd') { throw 'SpBcd is still in Specialize.xml' }
        [xml]$check = $new
        New-Item -ItemType Directory -Force $tmp | Out-Null
        [IO.File]::WriteAllText("$tmp\Specialize.xml", $new, (New-Object Text.UTF8Encoding $false))
        & robocopy.exe $tmp $dir Specialize.xml /B /IS /IT /R:0 /NP /NJH /NJS | Out-Null      # /B: the file belongs to TrustedInstaller
        if ([IO.File]::ReadAllText("$dir\Specialize.xml") -ne $new) { throw 'Specialize.xml was not replaced' }
        "removed the SpBcd step from Specialize.xml ($($xml.Length) -> $($new.Length) characters)"
    }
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
    $mark = "$bcd-system"
    [BcdStore]::MarkSystem($bcd, $mark)
    if ([BcdStore]::SystemFlag($mark) -ne 1) { throw 'the BCD was not marked as system store' }
    Run bcdedit.exe /store $mark /enum '{default}'              # still a valid store
    $to = "$s\EFI\Microsoft\Boot\BCD"
    Copy-Item -Force $mark $to
    if ((Get-FileHash $mark).Hash -ne (Get-FileHash $to).Hash) { throw 'BCD was not copied correctly' }
    if (-not (Test-Path "$s\EFI\BOOT\BOOTAA64.EFI")) { throw 'BOOTAA64.EFI is missing' }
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
