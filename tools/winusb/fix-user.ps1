<#
  Add the missing user to a spes Windows USB drive whose setup finished without one ("Other user" at sign-in). Run elevated.
    fix-user.ps1 -Out <folder for logs> [-Replayed <SYSTEM>]
  If Windows was not shut down completely the script stops and leaves SYSTEM, SYSTEM.LOG1 and SYSTEM.LOG2 in <Out>\hive
  (reg load refuses them): merge them with hive_replay.py and run again with -Replayed <output>.
  Windows runs adduser.cmd once before the next sign-in screen. Also copies the setup logs to <Out>. Erases nothing.
#>
param([Parameter(Mandatory)][string]$Out, [string]$Replayed)
$ErrorActionPreference = 'Stop'
New-Item -ItemType Directory -Force $Out | Out-Null
Start-Transcript -Path "$Out\fix-user.log" -Force | Out-Null
Add-Type -TypeDefinition @"
using System; using System.Runtime.InteropServices; using System.Text;
public static class Off {
  [DllImport("offreg.dll", CharSet = CharSet.Unicode)] static extern uint OROpenHive(string f, out IntPtr h);
  [DllImport("offreg.dll", CharSet = CharSet.Unicode)] static extern uint OROpenKey(IntPtr h, string k, out IntPtr r);
  [DllImport("offreg.dll", CharSet = CharSet.Unicode)] static extern uint ORSetValue(IntPtr k, string n, uint t, byte[] d, uint c);
  [DllImport("offreg.dll", CharSet = CharSet.Unicode)] static extern uint ORSaveHive(IntPtr h, string f, uint major, uint minor);
  static void Ok(uint rc, string what) { if (rc != 0) throw new Exception(what + ": error " + rc); }
  public static void Arm(string from, string to, string cmd) {
    IntPtr h, k; Ok(OROpenHive(from, out h), "open hive"); Ok(OROpenKey(h, "Setup", out k), "Setup key");
    var sz = Encoding.Unicode.GetBytes(cmd + "\0");
    Ok(ORSetValue(k, "CmdLine", 1, sz, (uint)sz.Length), "CmdLine");
    Ok(ORSetValue(k, "SetupType", 4, BitConverter.GetBytes(2), 4), "SetupType");
    Ok(ORSaveHive(h, to, 6, 3), "save hive");
  }
}
"@
function Robo($from, $to, $file) { & robocopy.exe $from $to $file /B /IS /IT /R:1 /W:1 /NP /NJH /NJS | Out-Null; if ($LASTEXITCODE -ge 8) { throw "copy of $file failed ($LASTEXITCODE)" } }
try {
    $v = @(Get-Volume | Where-Object { $_.FileSystemLabel -eq 'SPESWIN' -and $_.DriveLetter })
    if ($v.Count -ne 1) { throw "expected one SPESWIN volume, found $($v.Count)" }
    if ((Get-Partition -DriveLetter $v[0].DriveLetter | Get-Disk).BusType -ne 'USB') { throw 'SPESWIN is not on a USB drive' }
    $w = "$($v[0].DriveLetter):"
    & robocopy.exe "$w\Windows\Panther" "$Out\Panther" /E /B /R:0 /NP | Out-Null
    foreach ($f in 'setup.log', 'user.log') { if (Test-Path "$w\spes\$f") { Copy-Item -Force "$w\spes\$f" $Out } }
    if (Test-Path "$w\SpesTouch.log") { Copy-Item -Force "$w\SpesTouch.log" $Out }

    $cfg = "$w\Windows\System32\config"; $t = Join-Path $env:TEMP 'spes-hive'
    Remove-Item -Recurse -Force $t -ErrorAction SilentlyContinue; New-Item -ItemType Directory -Force "$t\new", "$t\now" | Out-Null
    Robo $cfg $t 'SYSTEM'
    $b = [IO.File]::ReadAllBytes("$t\SYSTEM")
    $cmd = 'cmd.exe /c C:\spes\adduser.cmd'
    if ([BitConverter]::ToUInt32($b, 4) -eq [BitConverter]::ToUInt32($b, 8)) {
        [Off]::Arm("$t\SYSTEM", "$t\new\SYSTEM", $cmd)
    } else {
        $keep = "$Out\hive"; New-Item -ItemType Directory -Force $keep | Out-Null
        foreach ($f in 'SYSTEM', 'SYSTEM.LOG1', 'SYSTEM.LOG2') { Robo $cfg "$t\now" $f }
        & attrib.exe -s -h "$t\now\*"
        if (-not $Replayed) { Copy-Item -Force "$t\now\*" $keep; throw "the registry needs its logs replayed, see $keep" }
        foreach ($f in 'SYSTEM', 'SYSTEM.LOG1', 'SYSTEM.LOG2') {          # <Replayed> must come from exactly this state
            if ((Get-FileHash "$t\now\$f").Hash -ne (Get-FileHash "$keep\$f").Hash) { throw "$f changed since it was replayed" }
        }
        [Off]::Arm($Replayed, "$t\new\SYSTEM", $cmd)
        foreach ($f in 'SYSTEM.LOG1', 'SYSTEM.LOG2') { Remove-Item -Force "$cfg\$f" }        # merged into the new SYSTEM
    }
    Copy-Item -Force "$PSScriptRoot\adduser.cmd" "$w\spes\"
    Copy-Item -Force "$t\SYSTEM" "$Out\SYSTEM.before"
    Robo "$t\new" $cfg 'SYSTEM'
    Robo $cfg "$t" 'SYSTEM'
    if ((Get-FileHash "$t\SYSTEM").Hash -ne (Get-FileHash "$t\new\SYSTEM").Hash) { throw 'the registry was not written correctly' }
    Write-VolumeCache -DriveLetter $w[0]
    & icacls.exe $Out /grant '*S-1-5-32-545:(OI)(CI)RX' /T /C | Out-Null
    'RESULT: OK'
} catch { "RESULT: FAILED: $_"; $_.ScriptStackTrace } finally { Stop-Transcript | Out-Null }
