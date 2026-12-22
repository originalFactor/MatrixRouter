# Builds frontend + backend, runs all tests (unless -SkipTests), stages a
# self-contained Windows x64 release directory, and zips it under dist/.
param(
    [string]$Version = "0.1.0",
    [switch]$SkipTests
)
$ErrorActionPreference = "Stop"
$root = Split-Path -Parent $PSScriptRoot
Set-Location $root

Write-Host "==> Building frontend"
& powershell -ExecutionPolicy Bypass -File (Join-Path $root "scripts\build_frontend.ps1")
if ($LASTEXITCODE -ne 0) { throw "frontend build failed" }

Write-Host "==> Building backend"
& cmd /c "`"$root\scripts\build.bat`""
if ($LASTEXITCODE -ne 0) { throw "backend build failed" }

if (-not $SkipTests) {
    Write-Host "==> Running CTest"
    & cmd /c "ctest --test-dir `"$root\build`" --output-on-failure"
    if ($LASTEXITCODE -ne 0) { throw "ctest failed" }

    Write-Host "==> Running sidecar tests"
    Push-Location (Join-Path $root "sidecar")
    try {
        & node --test test/
        if ($LASTEXITCODE -ne 0) { throw "sidecar tests failed" }
    } finally {
        Pop-Location
    }

    Write-Host "==> Running live e2e tests"
    & node (Join-Path $root "scripts\e2e_test.mjs")
    if ($LASTEXITCODE -ne 0) { throw "e2e tests failed" }
}

$name = "matrixrouter-$Version-win-x64"
$distRoot = Join-Path $root "dist"
$stage = Join-Path $distRoot $name
if (Test-Path $stage) { Remove-Item -Recurse -Force $stage }
New-Item -ItemType Directory -Path $stage -Force | Out-Null

Write-Host "==> Staging $stage"
Copy-Item (Join-Path $root "build\matrixrouter.exe") $stage
Get-ChildItem (Join-Path $root "build") -Filter "*.dll" | Where-Object {
    $_.Name -notlike "gw_example_*"
} | ForEach-Object { Copy-Item $_.FullName $stage }

New-Item -ItemType Directory -Path (Join-Path $stage "plugins") -Force | Out-Null
foreach ($plugin in @("gw_example_c.dll", "gw_example_cpp.dll")) {
    $src = Join-Path $root "build\$plugin"
    if (Test-Path $src) { Copy-Item $src (Join-Path $stage "plugins") }
}

foreach ($dir in @("sidecar\src", "docs", "migrations", "plugin-sdk")) {
    $src = Join-Path $root $dir
    if (Test-Path $src) {
        $dest = Join-Path $stage $dir
        New-Item -ItemType Directory -Path (Split-Path -Parent $dest) -Force | Out-Null
        Copy-Item -Recurse $src $dest
    }
}
Copy-Item (Join-Path $root "sidecar\package.json") (Join-Path $stage "sidecar")
Copy-Item (Join-Path $root "config.example.json") $stage
Copy-Item (Join-Path $root "README.md") $stage
New-Item -ItemType Directory -Path (Join-Path $stage "scripts") -Force | Out-Null
foreach ($script in @("mock_upstream.mjs", "e2e_test.mjs", "build.bat")) {
    Copy-Item (Join-Path $root "scripts\$script") (Join-Path $stage "scripts")
}

$zip = Join-Path $distRoot "$name.zip"
if (Test-Path $zip) { Remove-Item -Force $zip }
Compress-Archive -Path (Join-Path $stage "*") -DestinationPath $zip
Write-Host "Package ready: $zip"
Get-ChildItem $stage | Select-Object Name, Length | Format-Table -AutoSize
