# TotalThumbs - wipes Explorer's thumbnail + icon caches and restarts Explorer.
# Open Explorer windows will close (that's required to unlock the cache files).
param([string]$UserLocalAppData = $env:LOCALAPPDATA, [switch]$NoLayoutRestore)
$ErrorActionPreference = 'Continue'
. (Join-Path $PSScriptRoot 'common.ps1')
$layoutScript = Join-Path $PSScriptRoot 'desktop-layout.ps1'
$layoutDir = Join-Path $UserLocalAppData 'TotalThumbs'
$useLayout = (-not $NoLayoutRestore) -and (Test-Path -LiteralPath $layoutScript)
if ($useLayout) { . $layoutScript }

$dir = Join-Path $UserLocalAppData 'Microsoft\Windows\Explorer'
function Get-CacheFiles {
    $f = @()
    $f += Get-ChildItem -LiteralPath $dir -Filter 'thumbcache_*.db' -Force -ErrorAction SilentlyContinue
    $f += Get-ChildItem -LiteralPath $dir -Filter 'iconcache_*.db' -Force -ErrorAction SilentlyContinue
    $legacy = Join-Path $UserLocalAppData 'IconCache.db'
    if (Test-Path -LiteralPath $legacy) { $f += Get-Item -LiteralPath $legacy -Force }
    return $f
}

Write-Host 'Resetting thumbnail and icon caches - Explorer will restart...'
# Remember where every desktop icon sits, so the restart doesn't scatter them.
$layoutSaved = $false
if ($useLayout) {
    try { $layoutSaved = Save-DesktopLayout -Dir $layoutDir } catch { Write-Host "Desktop layout not saved: $($_.Exception.Message)" }
}
$before = @(Get-CacheFiles).Count
$locked = @()
for ($round = 1; $round -le 3; $round++) {
    Stop-ThumbnailSurrogates
    Get-Process explorer -ErrorAction SilentlyContinue | Stop-Process -Force -ErrorAction SilentlyContinue
    for ($i = 0; $i -lt 40; $i++) {
        $locked = @()
        foreach ($file in (Get-CacheFiles)) {
            try { Remove-Item -LiteralPath $file.FullName -Force -ErrorAction Stop } catch { $locked += $file.Name }
        }
        if ($locked.Count -eq 0) { break }
        Start-Sleep -Milliseconds 100
    }
    if ($locked.Count -eq 0) { break }
}

Start-Sleep -Milliseconds 1500   # Windows usually restarts the shell by itself
Start-ExplorerUnelevated
& "$env:WINDIR\System32\ie4uinit.exe" -show 2>$null

if ($layoutSaved) {
    try { [void](Restore-DesktopLayout -Dir $layoutDir) } catch { Write-Host "Desktop layout not restored: $($_.Exception.Message)" }
}

if ($locked.Count -eq 0) {
    Write-Host "Done: removed $before cache file(s). Thumbnails will be rebuilt as you browse."
} else {
    Write-Host "Removed what was possible; still locked: $($locked -join ', '). Sign out/in and run again if thumbnails look stale."
}
