# TotalThumbs - shared helpers for install / repair / uninstall (PowerShell 5.1+)
$TT_CLSID = '{7B3E1C52-4D2A-4F8B-9C61-2E5A7D0F3B19}'        # stream-initialized provider
$TT_CLSID_ITEM = '{7B3E1C52-4D2A-4F8B-9C61-2E5A7D0F3B1A}'   # item-initialized provider (.gltf: needs the folder for .bin/textures)
$TT_THUMB = '{e357fccd-a995-4576-b01f-234630154e96}'   # IThumbnailProvider shell extension slot
$TT_EXTS  = @('.stl', '.obj', '.step', '.stp', '.fbx', '.fpx', '.3mf', '.glb', '.gltf', '.usdz')
$TT_ITEM_EXTS = @('.gltf')
$TT_DIR   = Join-Path $env:ProgramFiles 'TotalThumbs'
$TT_TASK  = 'TotalThumbs Repair'
$TT_SURROGATE = 'AB8902B4-09CA-4BB6-B78D-A8F59079A8D5'   # Explorer's isolated thumbnail process

function Test-Admin {
    ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole(
        [Security.Principal.WindowsBuiltInRole]::Administrator)
}

function Get-TTClsid([string]$ext) { if ($TT_ITEM_EXTS -contains $ext) { $TT_CLSID_ITEM } else { $TT_CLSID } }
function Test-TTClsid($value) { $value -eq $TT_CLSID -or $value -eq $TT_CLSID_ITEM }

function Get-CurrentSid { [Security.Principal.WindowsIdentity]::GetCurrent().User.Value }

# Registry access through .NET (handles odd ProgID names such as " Orca.Slicer.1" with a leading space)
function Get-MachineBase { [Microsoft.Win32.RegistryKey]::OpenBaseKey('LocalMachine', 'Registry64') }
function Get-UserBase([string]$Sid) {
    if (-not $Sid -or $Sid -eq (Get-CurrentSid)) { return [Microsoft.Win32.RegistryKey]::OpenBaseKey('CurrentUser', 'Registry64') }
    $u = [Microsoft.Win32.RegistryKey]::OpenBaseKey('Users', 'Registry64').OpenSubKey($Sid, $true)
    if (-not $u) { throw "Registry hive of user $Sid is not loaded" }
    return $u
}
function RegGet($base, [string]$sub, [string]$name) {
    $k = $base.OpenSubKey($sub)
    if (-not $k) { return $null }
    try { return $k.GetValue($name) } finally { $k.Close() }
}
function RegSet($base, [string]$sub, [string]$name, $value, [string]$kind = 'String') {
    $k = $base.CreateSubKey($sub)
    try { $k.SetValue($name, $value, [Microsoft.Win32.RegistryValueKind]$kind) } finally { $k.Close() }
}
function RegDelValue($base, [string]$sub, [string]$name) {
    $k = $base.OpenSubKey($sub, $true)
    if (-not $k) { return }
    try { $k.DeleteValue($name, $false) } finally { $k.Close() }
}
function RegDelTree($base, [string]$sub) { try { $base.DeleteSubKeyTree($sub, $false) } catch { } }
function RegValueNames($base, [string]$sub) {
    $k = $base.OpenSubKey($sub)
    if (-not $k) { return @() }
    try { return @($k.GetValueNames()) } finally { $k.Close() }
}

# All ProgIDs that may take precedence over the extension-level handler for $ext
function Get-ProgIds($userBase, $machineBase, [string]$ext) {
    $set = New-Object 'System.Collections.Generic.HashSet[string]'
    foreach ($b in @($userBase, $machineBase)) {
        $d = RegGet $b "Software\Classes\$ext" ''
        if ($d) { [void]$set.Add([string]$d) }
        foreach ($n in (RegValueNames $b "Software\Classes\$ext\OpenWithProgids")) { if ($n) { [void]$set.Add($n) } }
    }
    $fe = "Software\Microsoft\Windows\CurrentVersion\Explorer\FileExts\$ext"
    $uc = RegGet $userBase "$fe\UserChoice" 'ProgId'
    if ($uc) { [void]$set.Add([string]$uc) }
    foreach ($n in (RegValueNames $userBase "$fe\OpenWithProgids")) { if ($n) { [void]$set.Add($n) } }
    return @($set)
}

function Stop-ThumbnailSurrogates {
    Get-CimInstance Win32_Process -Filter "Name='dllhost.exe'" -ErrorAction SilentlyContinue |
        Where-Object { $_.CommandLine -match $TT_SURROGATE } |
        ForEach-Object { Stop-Process -Id $_.ProcessId -Force -ErrorAction SilentlyContinue }
}

# Starts Explorer with a normal (non-elevated) token even when called from an elevated script.
function Start-ExplorerUnelevated {
    if (Get-Process explorer -ErrorAction SilentlyContinue) { return }
    if (-not (Test-Admin)) { Start-Process "$env:WINDIR\explorer.exe"; return }
    try {
        $user = (Get-CimInstance Win32_ComputerSystem).UserName
        $tn = 'TotalThumbs-StartExplorer'
        $a = New-ScheduledTaskAction -Execute "$env:WINDIR\explorer.exe"
        $p = New-ScheduledTaskPrincipal -UserId $user -LogonType Interactive -RunLevel Limited
        Register-ScheduledTask -TaskName $tn -Action $a -Principal $p -Force | Out-Null
        Start-ScheduledTask -TaskName $tn
        Start-Sleep -Seconds 3
        Unregister-ScheduledTask -TaskName $tn -Confirm:$false
    } catch {
        Start-Process "$env:WINDIR\explorer.exe"
    }
}
