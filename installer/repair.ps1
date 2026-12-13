# TotalThumbs - (re)claims the thumbnail slot for STL/OBJ/STEP/FBX/FPX/3MF/GLB/glTF/USDZ.
# Runs at install time and at every logon (scheduled task), so slicers / PowerToys / app updates
# that re-register their own thumbnailers cannot silently take the files back.
param([string]$UserSid)
$ErrorActionPreference = 'Continue'
. (Join-Path $PSScriptRoot 'common.ps1')

$ub = Get-UserBase $UserSid
$mb = Get-MachineBase
$admin = Test-Admin
$log = New-Object 'System.Collections.Generic.List[string]'

function Claim($base, [string]$keyName, [string]$scope, [string]$chainProgId, [string]$clsid) {
    $sub = "Software\Classes\$keyName\ShellEx\$TT_THUMB"
    $old = RegGet $base $sub ''
    if ($old -eq $clsid) { return }
    if (Test-TTClsid $old) {
        # ours, but the other provider flavour: switch without touching the backup
        RegSet $base $sub '' $clsid
        $log.Add("[$scope] $keyName  (switched to $clsid)")
        return
    }
    if ($old) {
        $bkName = "handler|$keyName"
        if (-not (RegGet $base 'Software\TotalThumbs\Backup' $bkName)) { RegSet $base 'Software\TotalThumbs\Backup' $bkName $old }
        # files on a shared ProgID that are not 3D models get handed back to this handler
        if ($chainProgId) { RegSet $base 'Software\TotalThumbs\Chain' $chainProgId $old }
    } else {
        RegSet $base 'Software\TotalThumbs\Created' $keyName '1'
    }
    RegSet $base $sub '' $clsid
    $log.Add("[$scope] $keyName  (previous: $(if ($old) { $old } else { 'none' }))")
}

foreach ($ext in $TT_EXTS) {
    $clsid = Get-TTClsid $ext
    Claim $ub $ext 'user' $null $clsid
    Claim $ub "SystemFileAssociations\$ext" 'user' $null $clsid
    if ($admin) {
        Claim $mb $ext 'machine' $null $clsid
        Claim $mb "SystemFileAssociations\$ext" 'machine' $null $clsid
    }
    # A ProgID-level handler beats the extension-level one: claim only ProgIDs that actually carry one.
    foreach ($progId in (Get-ProgIds $ub $mb $ext)) {
        $sub = "Software\Classes\$progId\ShellEx\$TT_THUMB"
        $h = RegGet $ub $sub ''
        if (-not $h) { $h = RegGet $mb $sub '' }
        if ($h -and -not (Test-TTClsid $h)) { Claim $ub $progId 'user/progid' $progId $clsid }
    }
}

if ($log.Count -gt 0) {
    Write-Output '3D Model Thumbnail Generator repair - claimed:'
    $log | ForEach-Object { Write-Output "  $_" }
} else {
    Write-Output '3D Model Thumbnail Generator repair - all thumbnail registrations intact.'
}
