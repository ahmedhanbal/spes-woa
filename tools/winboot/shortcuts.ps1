# Called by 7-shortcuts.cmd as administrator
$sh = New-Object -ComObject WScript.Shell
function Add-Link($folder, $name, $exe, $arguments, $icon) {
    $l = $sh.CreateShortcut("$folder\$name.lnk"); $l.TargetPath = $exe; $l.Arguments = $arguments
    $l.WorkingDirectory = 'C:\spes\bin'; $l.IconLocation = $icon; $l.Save()
}
$programs = "$env:ProgramData\Microsoft\Windows\Start Menu\Programs"; $res = "$env:SystemRoot\System32\imageres.dll"
Add-Link $programs 'Screenshot' 'C:\spes\bin\shot.exe' '' "$env:SystemRoot\System32\shell32.dll,139"
foreach ($f in $programs, "$env:PUBLIC\Desktop") {
    Add-Link $f 'Restart to Android' 'C:\spes\bin\spesboot.exe' 'android' "$res,229"
    Add-Link $f 'Restart to OrangeFox' 'C:\spes\bin\spesboot.exe' 'recovery' "$res,228"
}
