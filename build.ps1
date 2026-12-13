# Builds 64-bit + 32-bit DLLs (static CRT, no dependencies) and assembles the dist\ folder.
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $MyInvocation.MyCommand.Path
Set-Location $root

foreach ($cfg in @(@{ Dir = 'build64'; Arch = 'x64' }, @{ Dir = 'build32'; Arch = 'Win32' })) {
    if (-not (Test-Path "$($cfg.Dir)\CMakeCache.txt")) {
        cmake -S . -B $cfg.Dir -G "Visual Studio 17 2022" -A $cfg.Arch | Out-Host
        if ($LASTEXITCODE) { throw "cmake configure failed ($($cfg.Arch))" }
    }
    cmake --build $cfg.Dir --config Release | Out-Host
    if ($LASTEXITCODE) { throw "build failed ($($cfg.Arch))" }
}

$dist = Join-Path $root 'dist'
New-Item -ItemType Directory -Force $dist | Out-Null
Copy-Item "build64\Release\TotalThumbs64.dll" $dist -Force
Copy-Item "build32\Release\TotalThumbs32.dll" $dist -Force
Copy-Item "build64\Release\thumbtest.exe" $dist -Force
Copy-Item "build64\Release\TotalThumbsRender.exe" $dist -Force
Copy-Item "installer\*" $dist -Force
Write-Host "dist ready: $dist"
