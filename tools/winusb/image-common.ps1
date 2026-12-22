# Helpers of build-usb.ps1 and ../winufs/build-ufs.ps1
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
  [DllImport("offreg.dll", CharSet = CharSet.Unicode)] static extern uint OREnumKey(IntPtr h, uint i, System.Text.StringBuilder n, ref uint c, IntPtr cls, IntPtr cc, IntPtr t);
  // For a volume in a mounted VHDX bcdedit stores "partition in <PC path>\x.vhdx", which the phone cannot find: keep only
  // the partition and disk GUIDs, as for a real disk. Element: 16 bytes options, then u32 type 6, flags, size, 0,
  // partition GUID, u32 parent (0 = disk, 6 = file), u32 0 = GPT, disk GUID, 16 bytes 0.
  public static byte[] PlainDevice(byte[] d) {
    if (d.Length < 88 || BitConverter.ToInt32(d, 16) != 6) throw new Exception("unexpected BCD device");
    var r = new byte[88]; Array.Copy(d, r, 72); r[24] = 0x48; r[25] = r[26] = r[27] = 0; Array.Clear(r, 48, 4);
    return r;
  }
  static void PlainDevices(IntPtr h) {
    IntPtr os, e; Ok(OROpenKey(h, "Objects", out os), "Objects");
    for (uint i = 0; ; i++) {
      var n = new System.Text.StringBuilder(64); uint c = 64;
      if (OREnumKey(os, i, n, ref c, IntPtr.Zero, IntPtr.Zero, IntPtr.Zero) != 0) break;
      foreach (var x in new[] { "11000001", "21000001" }) {
        if (OROpenKey(os, n + "\\Elements\\" + x, out e) != 0) continue;
        uint t, z = 4096; var d = new byte[4096]; Ok(ORGetValue(e, null, "Element", out t, d, ref z), "Element");
        Array.Resize(ref d, (int)z); d = PlainDevice(d); Ok(ORSetValue(e, "Element", 3, d, (uint)d.Length), "Element"); ORCloseKey(e);
      }
    }
    ORCloseKey(os);
  }
  public static void MarkSystem(string from, string to) {
    IntPtr h, k; Ok(OROpenHive(from, out h), "OROpenHive"); Ok(OROpenKey(h, "Description", out k), "Description");
    var sz = System.Text.Encoding.Unicode.GetBytes("BCD00000000\0");
    Ok(ORSetValue(k, "KeyName", 1, sz, (uint)sz.Length), "KeyName");
    Ok(ORSetValue(k, "System", 4, BitConverter.GetBytes(1), 4), "System");
    Ok(ORSetValue(k, "TreatAsSystem", 4, BitConverter.GetBytes(1), 4), "TreatAsSystem");
    PlainDevices(h);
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
  // Phone partition image: "SPESIMG1", u64 size, then records { u64 offset, u32 length, u32 kind } with data for kind 1;
  // kind 0 = zeros, kind 2 = end. Read by apply_image.c. Returns the SHA-256 of the whole partition.
  public static string Export(int disk, long from, long size, string path) {
    const int B = 1 << 20; var a = new byte[B]; long data = 0, next = 0;
    using (var sha = new System.Security.Cryptography.SHA256CryptoServiceProvider()) using (var s = Open(disk, false))
    using (var o = new BinaryWriter(new FileStream(path, FileMode.Create, FileAccess.Write, FileShare.None, B))) {
      o.Write(System.Text.Encoding.ASCII.GetBytes("SPESIMG1")); o.Write(size);
      for (long at = 0; at < size; at += B) {
        int len = (int)Math.Min(B, size - at);
        if (Fill(s, from + at, a, len) != len) throw new IOException("short read at " + at);
        sha.TransformBlock(a, 0, len, null, 0);
        bool zero = true; for (int i = 0; i < len; i += 8) if (BitConverter.ToInt64(a, i) != 0) { zero = false; break; }
        o.Write(at); o.Write(len); o.Write(zero ? 0 : 1); if (!zero) { o.Write(a, 0, len); data += len; }
        if (at >= next) { Console.WriteLine("export " + at * 100 / size + "%  " + data / B + " MB"); next = at + size / 10; }
      }
      o.Write(size); o.Write(0); o.Write(2); sha.TransformFinalBlock(a, 0, 0);
      return BitConverter.ToString(sha.Hash).Replace("-", "").ToLowerInvariant();
    }
  }
  public static void Put(int disk, long at, byte[] b) { using (var d = Open(disk, true)) { d.Position = at; d.Write(b, 0, b.Length); } }
}
public static class Vhd {
  [StructLayout(LayoutKind.Sequential)] struct Storage { public int Id; public Guid Vendor; }
  [StructLayout(LayoutKind.Sequential)] struct Create { public int Version; public Guid Id; public ulong Max; public uint Block, Sector; public IntPtr Parent, Source; }
  [DllImport("virtdisk.dll", CharSet = CharSet.Unicode)]
  static extern uint CreateVirtualDisk(ref Storage t, string path, uint access, IntPtr sd, uint flags, uint prov, ref Create p, IntPtr ov, out IntPtr h);
  [DllImport("kernel32.dll")] static extern bool CloseHandle(IntPtr h);
  // expandable VHDX with 4096-byte sectors like UFS (diskpart cannot make one)
  public static void Create4K(string path, long size) {
    var t = new Storage { Id = 3, Vendor = new Guid("EC984AEC-A0F9-47e9-901F-71415A66345B") };
    var c = new Create { Version = 1, Max = (ulong)size, Sector = 4096 }; IntPtr h;
    uint rc = CreateVirtualDisk(ref t, path, 0x003f0000, IntPtr.Zero, 0, 0, ref c, IntPtr.Zero, out h);
    if (rc != 0) throw new System.ComponentModel.Win32Exception((int)rc); CloseHandle(h);
  }
}
"@

# stops unless the image and all files are there
function Test-Source($wim, $Index, $Drivers, $Hives) {
    $img = Get-WindowsImage -ImagePath $wim -Index $Index
    if ($img.Architecture -ne 12 -or $img.Build -notin 22621, 22631) { throw "need ARM64 22621/22631, got arch $($img.Architecture) build $($img.Build)" }
    foreach ($f in 'SpesTouch.inf', 'SpesTouch.sys', 'spestouch.cat', 'devcon.exe', 'spes-woa-test.cer') {
        if (-not (Test-Path "$Drivers\SpesTouch\$f")) { throw "missing $f" }
    }
    if (-not (Test-Path "$Drivers\SpesControl\SpesControl.exe")) { throw 'missing SpesControl\SpesControl.exe (CI artifact SpesControl)' }
    foreach ($f in 'SYSTEM', 'SOFTWARE') { if (-not (Test-Path "$Hives\$f")) { throw "missing hive $f" } }
    $img
}
# Windows, registry, touch driver, first-start script and boot files (no BCD) to the volumes $w and $s
function Install-Files($wim, $Index, $w, $s, $Drivers, $Hives) {
    Run dism.exe /English /Quiet /Apply-Image "/ImageFile:$wim" "/Index:$Index" "/ApplyDir:$w\" /Compact /CheckIntegrity
    "settings, touch driver, first-start script, boot files"
    foreach ($f in 'SYSTEM', 'SOFTWARE') {
        $to = "$w\Windows\System32\config\$f"
        Copy-Item -Force "$Hives\$f" $to                    # overwrites the contents, keeps the file's permissions
        if ((Get-FileHash $to).Hash -ne (Get-FileHash "$Hives\$f").Hash) { throw "hive $f was not copied correctly" }
        Remove-Item -Force "$to.LOG1", "$to.LOG2" -ErrorAction SilentlyContinue
    }
    New-Item -ItemType Directory -Force "$w\spes", "$w\Windows\Panther", "$s\EFI\Microsoft\Boot", "$s\EFI\BOOT" | Out-Null
    Copy-Item -Recurse -Force "$Drivers\SpesTouch" "$w\spes\"
    New-Item -ItemType Directory -Force "$w\Windows\System32\spes" | Out-Null
    Copy-Item -Force "$Drivers\SpesControl\SpesControl.exe" "$w\Windows\System32\spes\"      # setup.cmd makes the shortcuts
    Copy-Item -Force "$PSScriptRoot\setup.cmd" "$w\spes\"
    Copy-Item -Force "$PSScriptRoot\unattend.xml" "$w\Windows\Panther\unattend.xml"
    # bcdboot of an x64 host fails for an ARM64 image (193, bad exe format): copy the files, the BCD follows in step 5
    Copy-Item -Recurse -Force "$w\Windows\Boot\EFI\*" "$s\EFI\Microsoft\Boot"
    foreach ($d in 'Fonts', 'Resources') { Copy-Item -Recurse -Force "$w\Windows\Boot\$d" "$s\EFI\Microsoft\Boot" }
    Copy-Item -Force "$w\Windows\Boot\EFI\bootmgfw.efi" "$s\EFI\BOOT\BOOTAA64.EFI"
}
function Remove-SpBcd($w) {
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
}
function New-BootStore($s, $w) {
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
    if ([Text.Encoding]::Unicode.GetString([IO.File]::ReadAllBytes($mark)) -match 'vhdx') { throw 'the BCD still names the virtual disk file' }
    $to = "$s\EFI\Microsoft\Boot\BCD"
    Copy-Item -Force $mark $to
    if ((Get-FileHash $mark).Hash -ne (Get-FileHash $to).Hash) { throw 'BCD was not copied correctly' }
    if (-not (Test-Path "$s\EFI\BOOT\BOOTAA64.EFI")) { throw 'BOOTAA64.EFI is missing' }
}
