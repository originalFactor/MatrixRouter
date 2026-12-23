<#
.SYNOPSIS
    Unified project management script for MatrixRouter.

.DESCRIPTION
    Commands:
      setup     Verify the Windows toolchain and install workspace dependencies (vcpkg + npm).
      build     Build frontend and backend into frontend/dist and build/.
      publish   Build frontend and backend, run tests, and create a release zip under dist/.
      dev       Build frontend and backend, then run the gateway from the repository root.
      help      Show usage.

.EXAMPLE
    powershell -ExecutionPolicy Bypass -File .\manage.ps1 setup
    powershell -ExecutionPolicy Bypass -File .\manage.ps1 build
    powershell -ExecutionPolicy Bypass -File .\manage.ps1 publish -Version 0.2.0
    powershell -ExecutionPolicy Bypass -File .\manage.ps1 dev
#>
param(
    [Parameter(Position = 0)]
    [string]$Command = "help",

    [string]$Version = "0.1.0",
    [switch]$SkipTests,
    [string]$Config,
    [string]$AdminPassword,
    [switch]$SkipFrontend,
    [switch]$Help
)

$ErrorActionPreference = "Stop"
$root = $PSScriptRoot

function Write-Step {
    param([string]$Message)
    Write-Host ""
    Write-Host "==> $Message" -ForegroundColor Cyan
}

function Get-CommandPath {
    param([string]$Name)
    $cmd = Get-Command $Name -ErrorAction SilentlyContinue | Select-Object -First 1
    if ($cmd) { return $cmd.Source }
    return $null
}

function Get-NpmCommand {
    $cmd = Get-CommandPath "npm.cmd"
    if ($cmd) { return $cmd }
    return (Get-CommandPath "npm")
}

function Get-NodeMajorVersion {
    $node = Get-CommandPath "node"
    if (-not $node) { return $null }
    $output = & $node --version
    if ($LASTEXITCODE -ne 0) { return $null }
    if (($output -join "") -match '^v?(\d+)') { return [int]$Matches[1] }
    return $null
}

function Find-VsInstall {
    $pf86 = ${env:ProgramFiles(x86)}
    if ($pf86) {
        $known = @(
            (Join-Path $pf86 "Microsoft Visual Studio\18\BuildTools"),
            (Join-Path $pf86 "Microsoft Visual Studio\2022\BuildTools")
        )
        foreach ($p in $known) {
            if (Test-Path (Join-Path $p "VC\Auxiliary\Build\vcvars64.bat")) { return $p }
        }
        $vswhere = Join-Path $pf86 "Microsoft Visual Studio\Installer\vswhere.exe"
        if (Test-Path $vswhere) {
            $found = & $vswhere -latest -products * -property installationPath 2>$null | Select-Object -First 1
            if ($found -and (Test-Path (Join-Path $found "VC\Auxiliary\Build\vcvars64.bat"))) { return $found }
        }
    }
    return $null
}

function Find-Vcpkg {
    $roots = @()
    if ($env:VCPKG_ROOT) { $roots += $env:VCPKG_ROOT }
    if ($env:VCPKG_INSTALLATION_ROOT) { $roots += $env:VCPKG_INSTALLATION_ROOT }
    $roots += "C:\vcpkg"
    foreach ($r in $roots) {
        $candidate = Join-Path $r "vcpkg.exe"
        if (Test-Path $candidate) { return $candidate }
    }
    return (Get-CommandPath "vcpkg")
}

function Assert-SetupPrerequisites {
    $missing = @()
    $vsInstall = Find-VsInstall
    if (-not $vsInstall) {
        $missing += "Visual Studio Build Tools (MSVC x64 + Windows SDK)"
    }
    foreach ($tool in @("cmake", "ninja", "python")) {
        if (-not (Get-CommandPath $tool)) { $missing += $tool }
    }

    $nodeMajor = Get-NodeMajorVersion
    if ($null -eq $nodeMajor) {
        $missing += "Node.js >= 20"
    } elseif ($nodeMajor -lt 20) {
        throw "Node.js >= 20 is required, but found $(& node --version)."
    }
    if (-not (Get-NpmCommand)) { $missing += "npm" }

    $vcpkg = Find-Vcpkg
    if (-not $vcpkg) {
        $missing += "vcpkg (set VCPKG_ROOT or add vcpkg to PATH)"
    }

    if ($missing.Count -gt 0) {
        throw ("Missing prerequisites:`n  - " + ($missing -join "`n  - "))
    }

    $cmakeLine = (& cmake --version | Select-Object -First 1)
    if ($cmakeLine -match '(\d+)\.(\d+)') {
        $major = [int]$Matches[1]
        $minor = [int]$Matches[2]
        if ($major -lt 3 -or ($major -eq 3 -and $minor -lt 21)) {
            throw "CMake >= 3.21 is required, but found $cmakeLine."
        }
    }

    Write-Host ("  MSVC:   {0}" -f $vsInstall)
    Write-Host ("  CMake:  {0}" -f $cmakeLine)
    Write-Host ("  Python: {0}" -f ((& python --version 2>&1 | Select-Object -First 1)))
    Write-Host ("  Node:   {0}" -f (& node --version))
    Write-Host ("  vcpkg:  {0}" -f $vcpkg)
}

function Install-FrontendDeps {
    $npm = Get-NpmCommand
    if (-not $npm) { throw "npm was not found on PATH." }
    Push-Location (Join-Path $root "frontend")
    try {
        if (Test-Path "package-lock.json") {
            & $npm ci --no-audit --no-fund
        } else {
            & $npm install --no-audit --no-fund
        }
        if ($LASTEXITCODE -ne 0) {
            throw "npm dependency installation failed (exit code $LASTEXITCODE)."
        }
    } finally {
        Pop-Location
    }
}

function Build-Frontend {
    param([switch]$InstallDeps)
    $nodeModules = Join-Path $root "frontend\node_modules"
    if ($InstallDeps) {
        Write-Step "Installing frontend dependencies with npm"
        Install-FrontendDeps
    } elseif (-not (Test-Path $nodeModules)) {
        Write-Step "Installing frontend dependencies (node_modules missing)"
        Install-FrontendDeps
    }

    Write-Step "Building frontend"
    $npm = Get-NpmCommand
    if (-not $npm) { throw "npm was not found on PATH. Install Node.js >= 20 or run setup." }
    Push-Location (Join-Path $root "frontend")
    try {
        & $npm run build
        if ($LASTEXITCODE -ne 0) {
            throw "Frontend build failed (exit code $LASTEXITCODE)."
        }
    } finally {
        Pop-Location
    }
}

function Invoke-BackendBuild {
    $vsInstall = Find-VsInstall
    if (-not $vsInstall) {
        throw "Could not locate Visual Studio Build Tools (vcvars64.bat is required)."
    }
    $vcvars = Join-Path $vsInstall "VC\Auxiliary\Build\vcvars64.bat"
    $buildDir = Join-Path $root "build"
    $prefix = Join-Path $root "vcpkg_installed\x64-windows"

    $configure = 'cmake -S "' + $root + '" -B "' + $buildDir + '" -G Ninja -DCMAKE_BUILD_TYPE=Release'
    if (Test-Path (Join-Path $prefix "share\drogon\DrogonConfig.cmake")) {
        $configure += ' -DCMAKE_PREFIX_PATH="' + $prefix + '"'
    }
    $batch = 'call "' + $vcvars + '" >nul && ' + $configure + ' && cmake --build "' + $buildDir + '"'
    & cmd /d /c $batch
    if ($LASTEXITCODE -ne 0) {
        throw "Backend build failed (exit code $LASTEXITCODE)."
    }
}

function Invoke-Setup {
    Write-Step "Checking Windows build prerequisites"
    Assert-SetupPrerequisites
    $vcpkg = Find-Vcpkg

    Write-Step "Installing C++ dependencies with vcpkg (x64-windows)"
    $installRoot = Join-Path $root "vcpkg_installed"
    Push-Location $root
    try {
        & $vcpkg install --triplet x64-windows "--x-install-root=$installRoot"
        if ($LASTEXITCODE -ne 0) {
            throw "vcpkg install failed (exit code $LASTEXITCODE)."
        }
    } finally {
        Pop-Location
    }

    Write-Step "Installing frontend dependencies with npm"
    Install-FrontendDeps

    Write-Host ""
    Write-Host "Workspace setup complete." -ForegroundColor Green
    Write-Host "Next: powershell -ExecutionPolicy Bypass -File .\manage.ps1 dev"
}

function Invoke-Build {
    if ($SkipFrontend) {
        Write-Host "Skipping frontend build (-SkipFrontend)."
    } else {
        Build-Frontend
    }
    Write-Step "Building backend"
    Invoke-BackendBuild
}

function Invoke-Publish {
    Write-Step "Building and packaging release $Version"
    Build-Frontend -InstallDeps
    Write-Step "Building backend"
    Invoke-BackendBuild

    if (-not $SkipTests) {
        Write-Step "Running CTest"
        & ctest --test-dir (Join-Path $root "build") --output-on-failure
        if ($LASTEXITCODE -ne 0) {
            throw "CTest failed (exit code $LASTEXITCODE)."
        }

        Write-Step "Running sidecar tests"
        Push-Location (Join-Path $root "sidecar")
        try {
            & node --test test/
            if ($LASTEXITCODE -ne 0) {
                throw "Sidecar tests failed (exit code $LASTEXITCODE)."
            }
        } finally {
            Pop-Location
        }

        Write-Step "Running live e2e tests"
        & node (Join-Path $root "scripts\e2e_test.mjs")
        if ($LASTEXITCODE -ne 0) {
            throw "E2E tests failed (exit code $LASTEXITCODE)."
        }
    }

    Write-Step "Staging release package"
    $name = "matrixrouter-$Version-win-x64"
    $distRoot = Join-Path $root "dist"
    $stage = Join-Path $distRoot $name
    if (Test-Path $stage) { Remove-Item -Recurse -Force $stage }
    New-Item -ItemType Directory -Path $stage -Force | Out-Null

    Copy-Item (Join-Path $root "build\matrixrouter.exe") $stage
    Get-ChildItem (Join-Path $root "build") -Filter "*.dll" | Where-Object {
        $_.Name -notlike "gw_example_*"
    } | ForEach-Object { Copy-Item $_.FullName $stage }

    $pluginsDir = Join-Path $stage "plugins"
    New-Item -ItemType Directory -Path $pluginsDir -Force | Out-Null
    foreach ($plugin in @("gw_example_c.dll", "gw_example_cpp.dll")) {
        $src = Join-Path $root "build\$plugin"
        if (Test-Path $src) { Copy-Item $src $pluginsDir }
    }

    foreach ($dir in @("sidecar\src", "docs", "migrations", "plugin-sdk", "assets")) {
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
    Copy-Item (Join-Path $root "README-en.md") $stage
    Copy-Item (Join-Path $root "LICENSE") $stage
    $stagedScripts = Join-Path $stage "scripts"
    New-Item -ItemType Directory -Path $stagedScripts -Force | Out-Null
    foreach ($script in @("mock_upstream.mjs", "e2e_test.mjs")) {
        Copy-Item (Join-Path $root "scripts\$script") $stagedScripts
    }

    $zip = Join-Path $distRoot "$name.zip"
    if (Test-Path $zip) { Remove-Item -Force $zip }
    Compress-Archive -Path (Join-Path $stage "*") -DestinationPath $zip
    Write-Host "Package ready: $zip"
    Get-ChildItem $stage | Select-Object Name, Length | Format-Table -AutoSize
}

function Resolve-DevConfig {
    param([string]$ConfigPath)
    if ($ConfigPath) {
        if ([System.IO.Path]::IsPathRooted($ConfigPath)) {
            $candidate = $ConfigPath
        } else {
            $candidate = Join-Path $root $ConfigPath
        }
        if (-not (Test-Path -LiteralPath $candidate)) {
            throw "Config file not found: $candidate"
        }
        return (Resolve-Path -LiteralPath $candidate).Path
    }
    $local = Join-Path $root "config.json"
    if (Test-Path -LiteralPath $local) { return $local }
    $example = Join-Path $root "config.example.json"
    if (Test-Path -LiteralPath $example) { return $example }
    throw "No config file found. Pass -Config <path> or create config.json from config.example.json."
}

function Invoke-Dev {
    $configPath = Resolve-DevConfig -ConfigPath $Config

    $config = $null
    try {
        $config = Get-Content -LiteralPath $configPath -Raw | ConvertFrom-Json
    } catch {
        throw "Failed to parse config '$configPath': $($_.Exception.Message)"
    }

    if ($SkipFrontend) {
        Write-Host "Skipping frontend build (-SkipFrontend)."
    } else {
        Build-Frontend
    }
    Write-Step "Building backend"
    Invoke-BackendBuild

    $exe = Join-Path $root "build\matrixrouter.exe"
    if (-not (Test-Path $exe)) {
        throw "Gateway executable not found: $exe"
    }

    $passwordEnvName = "MATRIXROUTER_ADMIN_PASSWORD"
    if ($config.admin -and $config.admin.bootstrap_password_env) {
        $passwordEnvName = [string]$config.admin.bootstrap_password_env
    }
    $bootstrapUser = "admin"
    if ($config.admin -and $config.admin.bootstrap_username) {
        $bootstrapUser = [string]$config.admin.bootstrap_username
    }

    $previousPassword = [Environment]::GetEnvironmentVariable($passwordEnvName, "Process")
    $effectivePassword = $AdminPassword
    if (-not $effectivePassword) { $effectivePassword = $previousPassword }
    $usingDefaultPassword = $false
    if (-not $effectivePassword) {
        $effectivePassword = "ChangeMe-strong-password"
        $usingDefaultPassword = $true
    }

    $listen = "127.0.0.1"
    $port = 8080
    if ($config.listen) { $listen = [string]$config.listen }
    if ($config.port) { $port = [int]$config.port }
    $displayHost = $listen
    if ($displayHost -eq "0.0.0.0" -or $displayHost -eq "::") { $displayHost = "127.0.0.1" }

    Write-Step "Starting gateway"
    Write-Host "  Config:     $configPath"
    Write-Host ("  Admin UI:   http://{0}:{1}/admin/" -f $displayHost, $port)
    Write-Host "  Admin user: $bootstrapUser"
    if ($usingDefaultPassword) {
        Write-Host "  Password:   $effectivePassword (local development default; override with -AdminPassword or $passwordEnvName)"
    } elseif ($AdminPassword) {
        Write-Host "  Password:   (from -AdminPassword, passed via $passwordEnvName)"
    } else {
        Write-Host "  Password:   (from environment variable $passwordEnvName)"
    }

    [Environment]::SetEnvironmentVariable($passwordEnvName, $effectivePassword, "Process")
    $exitCode = 0
    Push-Location $root
    try {
        & $exe --config $configPath
        $exitCode = $LASTEXITCODE
    } finally {
        Pop-Location
        [Environment]::SetEnvironmentVariable($passwordEnvName, $previousPassword, "Process")
    }

    if ($exitCode -ne 0) {
        Write-Host "Gateway exited with code $exitCode." -ForegroundColor Yellow
        exit $exitCode
    }
}

function Show-Usage {
    @(
        "MatrixRouter project manager",
        "",
        "Usage:",
        "  powershell -ExecutionPolicy Bypass -File .\manage.ps1 <command> [options]",
        "",
        "Commands:",
        "  setup      Verify the toolchain and install workspace dependencies (vcpkg + npm).",
        "  build      Build frontend and backend into frontend/dist and build/.",
        "  publish    Build frontend/backend, run tests, and create dist/matrixrouter-<version>-win-x64.zip.",
        "  dev        Build frontend/backend and start the gateway from the repository root.",
        "  help       Show this help.",
        "",
        "Options:",
        "  -Version <ver>        Release version for publish (default: 0.1.0).",
        "  -SkipTests            Skip CTest, sidecar tests, and e2e during publish.",
        "  -Config <path>        Gateway config for dev (default: config.json, then config.example.json).",
        "  -AdminPassword <pw>   First-admin bootstrap password for dev (default: env or local dev value).",
        "  -SkipFrontend         Skip the frontend build during build and dev.",
        "",
        "Examples:",
        "  powershell -ExecutionPolicy Bypass -File .\manage.ps1 setup",
        "  powershell -ExecutionPolicy Bypass -File .\manage.ps1 build",
        "  powershell -ExecutionPolicy Bypass -File .\manage.ps1 publish -Version 0.2.0",
        "  powershell -ExecutionPolicy Bypass -File .\manage.ps1 publish -SkipTests",
        "  powershell -ExecutionPolicy Bypass -File .\manage.ps1 dev",
        "  powershell -ExecutionPolicy Bypass -File .\manage.ps1 dev -Config config.json"
    ) | ForEach-Object { Write-Host $_ }
}

if ($Help) {
    Show-Usage
    exit 0
}
if (-not $Command) { $Command = "help" }
$normalized = $Command.Trim().ToLowerInvariant()

try {
    switch ($normalized) {
        "setup"   { Invoke-Setup }
        "build"   { Invoke-Build }
        "publish" { Invoke-Publish }
        "release" { Invoke-Publish }
        "package" { Invoke-Publish }
        "dev"     { Invoke-Dev }
        "run"     { Invoke-Dev }
        "help"    { Show-Usage }
        default {
            Write-Host "Unknown command: $Command" -ForegroundColor Red
            Show-Usage
            exit 2
        }
    }
} catch {
    Write-Host ""
    Write-Host "ERROR: $($_.Exception.Message)" -ForegroundColor Red
    exit 1
}
