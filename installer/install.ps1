# 3D Model Thumbnail Generator installer: copies the thumbnail DLLs to Program Files, registers them for
# STL / OBJ / STEP / STP / FBX / FPX / 3MF / GLB / glTF / USDZ, keeps the registration self-healing, resets the icon cache.
param(
    [string]$UserSid,
    [string]$UserLocalAppData,
    [switch]$Elevated,      # internal: we are the elevated half started by the non-elevated half
    [switch]$NoCacheReset
)
$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot 'common.ps1')

if (-not (Test-Admin)) {
    Write-Host '3D Model Thumbnail Generator: requesting administrator rights...'
    $argList = @('-NoProfile', '-ExecutionPolicy', 'Bypass', '-File', "`"$PSCommandPath`"", '-Elevated',
                 '-UserSid', (Get-CurrentSid), '-UserLocalAppData', "`"$env:LOCALAPPDATA`"")
    try {
        $p = Start-Process powershell.exe -Verb RunAs -ArgumentList $argList -Wait -PassThru
    } catch {
        Write-Host 'Administrator rights were declined - nothing was installed.'
        exit 1
    }
    if ($p.ExitCode -ne 0) { Write-Host "Install failed (exit code $($p.ExitCode)). See $TT_DIR\install.log"; exit $p.ExitCode }
    # Back in the normal-user process: reset caches here so Explorer restarts un-elevated.
    if (-not $NoCacheReset) { & (Join-Path $PSScriptRoot 'reset-icon-cache.ps1') }
    Write-Host ''
    Write-Host '3D Model Thumbnail Generator installed. Use Medium icons or larger in Explorer to see thumbnails.'
    exit 0
}

if (-not $UserSid) { $UserSid = Get-CurrentSid }
if (-not $UserLocalAppData) { $UserLocalAppData = $env:LOCALAPPDATA }

New-Item -ItemType Directory -Force $TT_DIR | Out-Null
Start-Transcript -Path (Join-Path $TT_DIR 'install.log') -Force | Out-Null
$exit = 0
try {
    # ---- 1. files (a loaded old DLL can't be overwritten, but it can be renamed) ----
    Stop-ThumbnailSurrogates
    Get-ChildItem $TT_DIR -Filter '*.old' -ErrorAction SilentlyContinue | Remove-Item -Force -ErrorAction SilentlyContinue
    $files = 'TotalThumbs64.dll', 'TotalThumbs32.dll', 'TotalThumbsRender.exe', 'thumbtest.exe', 'common.ps1', 'repair.ps1', 'reset-icon-cache.ps1', 'desktop-layout.ps1',
             'uninstall.ps1', 'run-hidden.vbs', 'Uninstall.cmd', 'ResetIconCache.cmd',
             'SaveDesktopLayout.cmd', 'RestoreDesktopLayout.cmd', 'README.txt'
    foreach ($f in $files) {
        $src = Join-Path $PSScriptRoot $f
        if (-not (Test-Path -LiteralPath $src)) { continue }
        $dst = Join-Path $TT_DIR $f
        if ((Test-Path -LiteralPath $dst) -and ((Resolve-Path $src).Path -ne (Resolve-Path $dst).Path)) {
            try { Remove-Item -LiteralPath $dst -Force -ErrorAction Stop }
            catch { Rename-Item -LiteralPath $dst -NewName ("$f.{0}.old" -f (Get-Date -Format 'yyyyMMddHHmmss')) -Force }
        }
        if ((Resolve-Path $src).Path -ne $dst) { Copy-Item -LiteralPath $src -Destination $dst -Force }
    }
    # the handler Explorer loads: 64-bit on 64-bit Windows, 32-bit on 32-bit Windows (the 32-bit edition)
    $mainDll = if ([Environment]::Is64BitOperatingSystem) { 'TotalThumbs64.dll' } else { 'TotalThumbs32.dll' }
    if (-not (Test-Path (Join-Path $TT_DIR $mainDll))) { throw "$mainDll missing next to install.ps1 (64-bit Windows needs the 64-bit edition)" }

    # ---- 2. claim every registration level first, so whatever handler was there gets backed up
    #         (user ext, user SFA, machine ext, machine SFA, shadowing ProgIDs) ----
    & (Join-Path $TT_DIR 'repair.ps1') -UserSid $UserSid | Write-Host

    # ---- 3. COM registration (Explorer's own bitness; on 64-bit Windows also 32-bit for 32-bit apps' file dialogs) ----
    $r = Start-Process "$env:WINDIR\System32\regsvr32.exe" -ArgumentList '/s', "`"$TT_DIR\$mainDll`"" -Wait -PassThru
    if ($r.ExitCode -ne 0) { throw "regsvr32 ($mainDll) failed with code $($r.ExitCode)" }
    Write-Host "Registered thumbnail provider ($mainDll)."
    $dll32 = Join-Path $TT_DIR 'TotalThumbs32.dll'
    if ((Test-Path $dll32) -and (Test-Path "$env:WINDIR\SysWOW64\regsvr32.exe")) {
        $r = Start-Process "$env:WINDIR\SysWOW64\regsvr32.exe" -ArgumentList '/s', "`"$dll32`"" -Wait -PassThru
        if ($r.ExitCode -eq 0) { Write-Host 'Registered 32-bit thumbnail provider.' } else { Write-Host "32-bit registration failed ($($r.ExitCode)) - continuing." }
    }

    # ---- 4. make sure Windows is allowed to show / keep thumbnails ----
    $ub = Get-UserBase $UserSid
    $mb = Get-MachineBase
    $adv = 'Software\Microsoft\Windows\CurrentVersion\Explorer\Advanced'
    if ((RegGet $ub $adv 'IconsOnly') -eq 1) {
        RegSet $ub $adv 'IconsOnly' 0 'DWord'
        Write-Host 'Turned off "Always show icons, never thumbnails".'
    }
    $policyKeys = 'Software\Microsoft\Windows\CurrentVersion\Policies\Explorer', 'Software\Policies\Microsoft\Windows\Explorer'
    foreach ($b in @($ub, $mb)) {
        foreach ($pk in $policyKeys) {
            foreach ($name in 'DisableThumbnails', 'NoThumbnailCache', 'DisableThumbnailsOnNetworkFolders', 'DisableThumbnailCache') {
                if ((RegGet $b $pk $name) -eq 1) {
                    RegSet $b $pk $name 0 'DWord'
                    Write-Host "Cleared thumbnail-blocking policy $pk\$name."
                }
            }
        }
    }
    # Stop Disk Cleanup / Storage Sense from silently wiping the thumbnail cache.
    $vc = 'Software\Microsoft\Windows\CurrentVersion\Explorer\VolumeCaches\Thumbnail Cache'
    $auto = RegGet $mb $vc 'Autorun'
    if ($null -ne $auto -and $auto -ne 0) {
        if ($null -eq (RegGet $mb 'Software\TotalThumbs\Backup' 'ThumbCacheAutorun')) { RegSet $mb 'Software\TotalThumbs\Backup' 'ThumbCacheAutorun' $auto 'DWord' }
        RegSet $mb $vc 'Autorun' 0 'DWord'
        Write-Host 'Thumbnail cache is now protected from automatic cleanup.'
    }

    # ---- 5. self-healing: re-claim at every logon and daily ----
    $account = (New-Object Security.Principal.SecurityIdentifier($UserSid)).Translate([Security.Principal.NTAccount]).Value
    $action = New-ScheduledTaskAction -Execute "$env:WINDIR\System32\wscript.exe" -Argument "`"$TT_DIR\run-hidden.vbs`" `"$TT_DIR\repair.ps1`""
    $t1 = New-ScheduledTaskTrigger -AtLogOn -User $account
    $t1.Delay = 'PT2M'   # after PowerToys / slicers have started and possibly re-registered themselves
    $t2 = New-ScheduledTaskTrigger -Daily -At '12:00'
    $principal = New-ScheduledTaskPrincipal -UserId $account -LogonType Interactive -RunLevel Limited
    $settings = New-ScheduledTaskSettingsSet -AllowStartIfOnBatteries -DontStopIfGoingOnBatteries -StartWhenAvailable `
        -ExecutionTimeLimit (New-TimeSpan -Minutes 5)
    Register-ScheduledTask -TaskName $TT_TASK -Action $action -Trigger @($t1, $t2) -Principal $principal -Settings $settings `
        -Description 'Keeps 3D Model Thumbnail Generator registered as the thumbnail provider for STL/OBJ/STEP/FBX/3MF/glTF/USDZ files.' -Force | Out-Null
    Write-Host "Scheduled self-repair task '$TT_TASK' for $account."

    # ---- 6. Apps & Features entry ----
    $un = 'Software\Microsoft\Windows\CurrentVersion\Uninstall\TotalThumbs'
    RegSet $mb $un 'DisplayName' '3D Model Thumbnail Generator (STL, OBJ, STEP, FBX, 3MF, glTF, USDZ)'
    RegSet $mb $un 'DisplayVersion' '1.2.0'
    RegSet $mb $un 'Publisher' '3D Model Thumbnail Generator'
    RegSet $mb $un 'InstallLocation' $TT_DIR
    RegSet $mb $un 'DisplayIcon' "$env:WINDIR\System32\imageres.dll,-68"
    RegSet $mb $un 'UninstallString' "powershell.exe -NoProfile -ExecutionPolicy Bypass -File `"$TT_DIR\uninstall.ps1`""
    RegSet $mb $un 'NoModify' 1 'DWord'
    RegSet $mb $un 'NoRepair' 1 'DWord'

    # Elevated-only run (no non-elevated parent): reset the cache from here.
    if (-not $Elevated -and -not $NoCacheReset) {
        & (Join-Path $TT_DIR 'reset-icon-cache.ps1') -UserLocalAppData $UserLocalAppData
    }
    Write-Host 'Install complete.'
} catch {
    Write-Host "ERROR: $($_.Exception.Message)"
    $exit = 1
} finally {
    Stop-Transcript | Out-Null
}
exit $exit
