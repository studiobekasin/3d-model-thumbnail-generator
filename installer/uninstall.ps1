# TotalThumbs uninstaller: unregisters, restores the thumbnail handlers it replaced, removes files.
param([string]$UserSid, [string]$UserLocalAppData, [switch]$Elevated, [switch]$NoCacheReset)
$ErrorActionPreference = 'Continue'
. (Join-Path $PSScriptRoot 'common.ps1')

# Always run from a temp copy so the install folder (which may contain this script) can be deleted.
$tmp = Join-Path $env:TEMP 'TotalThumbsUninstall'
if ($PSScriptRoot.TrimEnd('\') -ne $tmp.TrimEnd('\')) {
    New-Item -ItemType Directory -Force $tmp | Out-Null
    Copy-Item (Join-Path $PSScriptRoot 'common.ps1'), (Join-Path $PSScriptRoot 'uninstall.ps1'), (Join-Path $PSScriptRoot 'reset-icon-cache.ps1'), (Join-Path $PSScriptRoot 'desktop-layout.ps1') $tmp -Force
    & (Join-Path $tmp 'uninstall.ps1') @PSBoundParameters
    exit $LASTEXITCODE
}

if (-not (Test-Admin)) {
    $argList = @('-NoProfile', '-ExecutionPolicy', 'Bypass', '-File', "`"$tmp\uninstall.ps1`"", '-Elevated',
                 '-UserSid', (Get-CurrentSid), '-UserLocalAppData', "`"$env:LOCALAPPDATA`"")
    try { Start-Process powershell.exe -Verb RunAs -ArgumentList $argList -Wait } catch { Write-Host 'Cancelled.'; exit 1 }
    if (-not $NoCacheReset) { & "$tmp\reset-icon-cache.ps1" }
    exit 0
}
if (-not $UserSid) { $UserSid = Get-CurrentSid }
if (-not $UserLocalAppData) { $UserLocalAppData = $env:LOCALAPPDATA }

Unregister-ScheduledTask -TaskName $TT_TASK -Confirm:$false -ErrorAction SilentlyContinue
Stop-ThumbnailSurrogates

$ub = Get-UserBase $UserSid
$mb = Get-MachineBase
foreach ($b in @($ub, $mb)) {
    # restore handlers we replaced
    foreach ($name in (RegValueNames $b 'Software\TotalThumbs\Backup')) {
        if (-not $name.StartsWith('handler|')) { continue }
        $keyName = $name.Substring(8)
        $sub = "Software\Classes\$keyName\ShellEx\$TT_THUMB"
        if (Test-TTClsid (RegGet $b $sub '')) {
            RegSet $b $sub '' (RegGet $b 'Software\TotalThumbs\Backup' $name)
            Write-Host "Restored previous thumbnail handler for $keyName"
        }
    }
    # remove any registration still pointing at us
    $names = New-Object 'System.Collections.Generic.HashSet[string]'
    foreach ($e in $TT_EXTS) {
        [void]$names.Add($e); [void]$names.Add("SystemFileAssociations\$e")
        foreach ($p in (Get-ProgIds $ub $mb $e)) { [void]$names.Add($p) }
    }
    foreach ($n in (RegValueNames $b 'Software\TotalThumbs\Created')) { [void]$names.Add($n) }
    foreach ($n in $names) {
        $sub = "Software\Classes\$n\ShellEx\$TT_THUMB"
        if (Test-TTClsid (RegGet $b $sub '')) { RegDelTree $b $sub }
    }
}
# unregister only after restoring: DllUnregisterServer deletes keys that still point at us
$pairs = if ([Environment]::Is64BitOperatingSystem) { @(@("$env:WINDIR\System32\regsvr32.exe", 'TotalThumbs64.dll'), @("$env:WINDIR\SysWOW64\regsvr32.exe", 'TotalThumbs32.dll')) }
         else { @(, @("$env:WINDIR\System32\regsvr32.exe", 'TotalThumbs32.dll')) }   # 32-bit Windows
foreach ($pair in $pairs) {
    $dll = Join-Path $TT_DIR $pair[1]
    if ((Test-Path $dll) -and (Test-Path $pair[0])) { Start-Process $pair[0] -ArgumentList '/u', '/s', "`"$dll`"" -Wait | Out-Null }
}
$auto = RegGet $mb 'Software\TotalThumbs\Backup' 'ThumbCacheAutorun'
if ($null -ne $auto) { RegSet $mb 'Software\Microsoft\Windows\CurrentVersion\Explorer\VolumeCaches\Thumbnail Cache' 'Autorun' $auto 'DWord' }
RegDelTree $ub 'Software\TotalThumbs'
RegDelTree $mb 'Software\TotalThumbs'
RegDelTree $mb 'Software\Microsoft\Windows\CurrentVersion\Uninstall\TotalThumbs'

Stop-ThumbnailSurrogates
if (Test-Path $TT_DIR) {
    Get-ChildItem $TT_DIR -Force | ForEach-Object {
        try { Remove-Item -LiteralPath $_.FullName -Force -ErrorAction Stop }
        catch { Rename-Item -LiteralPath $_.FullName -NewName "$($_.Name).old" -Force -ErrorAction SilentlyContinue }
    }
    Remove-Item -LiteralPath $TT_DIR -Force -ErrorAction SilentlyContinue
}
if (-not $Elevated -and -not $NoCacheReset) { & (Join-Path $PSScriptRoot 'reset-icon-cache.ps1') -UserLocalAppData $UserLocalAppData }
Write-Host '3D Model Thumbnail Generator removed.'
