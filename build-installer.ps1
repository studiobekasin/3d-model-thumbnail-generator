# Packs everything into ONE exe per edition:
#   release\3D-Model-Thumbnail-Generator-64-bit.exe   64-bit Windows (64-bit handler + 32-bit handler for 32-bit apps)
#   release\3D-Model-Thumbnail-Generator-32-bit.exe   32-bit Windows
# Run build.ps1 first (it builds both DLLs: build64\, build32\, dist\). Needs only the .NET Framework compiler that ships with Windows.
param([ValidateSet('x64', 'x86', 'both')][string]$Arch = 'both')
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $MyInvocation.MyCommand.Path
Set-Location $root

$csc = Join-Path $env:WINDIR 'Microsoft.NET\Framework64\v4.0.30319\csc.exe'
if (-not (Test-Path $csc)) { throw "csc.exe not found at $csc" }

$out = Join-Path $root 'release'
New-Item -ItemType Directory -Force $out | Out-Null
foreach ($a in $(if ($Arch -eq 'both') { 'x64', 'x86' } else { $Arch })) {
    # payload: scripts from installer\, binaries from dist\ (64-bit edition) or build32\Release (32-bit edition)
    $payload = if ($a -eq 'x64') {
        @(@{ Name = 'TotalThumbs64.dll';       Path = 'dist\TotalThumbs64.dll' },
          @{ Name = 'TotalThumbs32.dll';       Path = 'dist\TotalThumbs32.dll' },
          @{ Name = 'TotalThumbsRender.exe';   Path = 'dist\TotalThumbsRender.exe' },
          @{ Name = 'thumbtest.exe';           Path = 'dist\thumbtest.exe' })
    } else {
        @(@{ Name = 'TotalThumbs32.dll';       Path = 'build32\Release\TotalThumbs32.dll' },
          @{ Name = 'TotalThumbsRender.exe';   Path = 'build32\Release\TotalThumbsRender.exe' },
          @{ Name = 'thumbtest.exe';           Path = 'build32\Release\thumbtest.exe' })
    }
    foreach ($f in 'common.ps1', 'install.ps1', 'uninstall.ps1', 'repair.ps1', 'reset-icon-cache.ps1', 'desktop-layout.ps1',
                   'run-hidden.vbs', 'Uninstall.cmd', 'ResetIconCache.cmd', 'SaveDesktopLayout.cmd', 'RestoreDesktopLayout.cmd', 'README.txt') {
        $payload += @{ Name = $f; Path = "installer\$f" }
    }
    $bits = if ($a -eq 'x86') { '32' } else { '64' }
    $exe = Join-Path $out "3D-Model-Thumbnail-Generator-$bits-bit.exe"

    $cscArgs = @('/nologo', '/target:winexe', "/platform:$a", '/optimize+', "/out:$exe",
                 '/win32manifest:setup\app.manifest',
                 '/reference:System.Windows.Forms.dll', '/reference:System.Drawing.dll')
    foreach ($p in $payload) {
        $full = Join-Path $root $p.Path
        if (-not (Test-Path $full)) { throw "payload file missing: $($p.Path) (run build.ps1 first?)" }
        $cscArgs += "/resource:`"$full`",$($p.Name)"
    }
    $cscArgs += 'setup\Setup.cs', 'setup\ThumbCheck.cs'
    & $csc @cscArgs
    if ($LASTEXITCODE) { throw "csc failed ($LASTEXITCODE)" }
    Write-Host ("Built {0} ({1:N1} MB)" -f $exe, ((Get-Item $exe).Length / 1MB))
}

$sums = Get-ChildItem $out -Filter '3D-Model-Thumbnail-Generator-*.exe' | Sort-Object Name | ForEach-Object { "$((Get-FileHash $_.FullName -Algorithm SHA256).Hash)  $($_.Name)" }
[IO.File]::WriteAllLines((Join-Path $out 'SHA256SUMS.txt'), [string[]]$sums)
$sums
