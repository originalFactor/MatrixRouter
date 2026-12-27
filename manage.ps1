<#
.SYNOPSIS
    Unified project management script for MatrixRouter.

.DESCRIPTION
    Commands:
      setup     Verify the Windows MSVC toolchain and install workspace dependencies (vcpkg + npm).
      build     Build frontend and backend into frontend/dist and build/.
      publish   Build frontend and backend, run tests, and create a release zip under dist/.
      dev       Start Vite and the backend from .dev/build; rebuild and restart manually from the dashboard.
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

function Refresh-ProcessPath {
    $entries = @(
        [Environment]::GetEnvironmentVariable("Path", "User"),
        [Environment]::GetEnvironmentVariable("Path", "Machine")
    ) | Where-Object { $_ }
    if ($entries.Count -gt 0) {
        $env:Path = (($env:Path + ";" + ($entries -join ";")) -split ";" |
            Where-Object { $_ -and (Test-Path -LiteralPath $_ -PathType Container) } |
            Select-Object -Unique) -join ";"
    }
}

function Find-VsTool {
    param(
        [string]$VsInstall,
        [string]$Name
    )
    $candidates = @(
        (Join-Path $VsInstall "VC\Tools\Llvm\x64\bin\$Name"),
        (Join-Path $VsInstall "VC\Tools\Llvm\bin\$Name"),
        (Join-Path $VsInstall "LLVM\bin\$Name")
    )
    foreach ($candidate in $candidates) {
        if (Test-Path -LiteralPath $candidate -PathType Leaf) { return $candidate }
    }
    return Get-CommandPath $Name
}

function Find-MsvcCompiler {
    param([string]$VsInstall)
    $msvcRoot = Join-Path $VsInstall "VC\Tools\MSVC"
    if (Test-Path -LiteralPath $msvcRoot -PathType Container) {
        $candidate = Get-ChildItem -LiteralPath $msvcRoot -Directory |
            Sort-Object Name -Descending |
            ForEach-Object { Join-Path $_.FullName "bin\Hostx64\x64\cl.exe" } |
            Where-Object { Test-Path -LiteralPath $_ -PathType Leaf } |
            Select-Object -First 1
        if ($candidate) { return $candidate }
    }
    return Get-CommandPath "cl.exe"
}

function Find-Sccache {
    $path = Get-CommandPath "sccache.exe"
    if ($path) { return $path }
    $candidates = @(
        (Join-Path $env:USERPROFILE ".cargo\bin\sccache.exe"),
        (Join-Path $env:LOCALAPPDATA "sccache\sccache.exe"),
        "C:\Program Files\sccache\sccache.exe",
        "C:\ProgramData\chocolatey\bin\sccache.exe"
    )
    foreach ($candidate in $candidates) {
        if (Test-Path -LiteralPath $candidate -PathType Leaf) { return $candidate }
    }
    return $null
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
    Refresh-ProcessPath
    $missing = @()
    $vsInstall = Find-VsInstall
    if (-not $vsInstall) {
        $missing += "Visual Studio Build Tools (MSVC cl.exe x64 + Windows SDK)"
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

    $msvcCl = $null
    if ($vsInstall) {
        $msvcCl = Find-MsvcCompiler -VsInstall $vsInstall
    }
    $sccache = Find-Sccache
    if (-not $msvcCl) { $missing += "MSVC cl.exe (Visual Studio C++ x64 tools)" }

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

    Write-Host ("  VS:     {0}" -f $vsInstall)
    Write-Host ("  cl:     {0}" -f $msvcCl)
    Write-Host ("  sccache:{0}" -f $sccache)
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
    param(
        [string]$BuildDirectory = (Join-Path $root "build"),
        [bool]$EmbedFrontend = $true
    )
    Refresh-ProcessPath
    $vsInstall = Find-VsInstall
    if (-not $vsInstall) {
        throw "Could not locate Visual Studio Build Tools (vcvars64.bat is required)."
    }
    $vcvars = Join-Path $vsInstall "VC\Auxiliary\Build\vcvars64.bat"
    $msvcCl = Find-MsvcCompiler -VsInstall $vsInstall
    $sccache = Find-Sccache
    if (-not $msvcCl) { throw "Could not locate MSVC cl.exe in the Visual Studio C++ tools." }

    $buildDir = $BuildDirectory
    $prefix = Join-Path $root "vcpkg_installed\x64-windows"
    $cacheFile = Join-Path $buildDir "CMakeCache.txt"
    $needsConfigure = -not (Test-Path -LiteralPath (Join-Path $buildDir "build.ninja"))
    if (Test-Path -LiteralPath $cacheFile) {
        $cache = Get-Content -LiteralPath $cacheFile -Raw
        $compilerMatches = $cache -match '(?im)^CMAKE_C_COMPILER:(?:FILEPATH|STRING)=.*[\\/]cl(?:\.exe)?\r?$'
        $embedValue = if ($EmbedFrontend) { "ON" } else { "OFF" }
        $embedMatches = $cache -match ('(?im)^MR_EMBED_FRONTEND:BOOL=' + $embedValue + '\r?$')
        $incrementalMatches = $cache -match '(?im)^MR_INCREMENTAL_LINK:BOOL=ON\r?$'
        $cacheMode = if ($sccache) { 'ON' } else { 'OFF' }
        $cacheMatches = $cache -match ('(?im)^MR_CCACHE:BOOL=' + $cacheMode + '\r?$')
        if (-not $compilerMatches -or -not $embedMatches -or -not $incrementalMatches -or -not $cacheMatches) {
            Write-Step "Resetting CMake cache for the requested MSVC build mode"
            Remove-Item -LiteralPath $buildDir -Recurse -Force
            $needsConfigure = $true
        }
    } else {
        $needsConfigure = $true
    }

    $parallel = [Environment]::ProcessorCount
    $embedValue = if ($EmbedFrontend) { "ON" } else { "OFF" }
    $configure = 'cmake -S "' + $root + '" -B "' + $buildDir + '" -G Ninja' +
        ' -DCMAKE_BUILD_TYPE=Release' +
        ' -DCMAKE_EXPORT_COMPILE_COMMANDS=ON' +
        ' -DCMAKE_UNITY_BUILD=OFF' +
        ' -DMR_EMBED_FRONTEND=' + $embedValue +
        ' -DMR_INCREMENTAL_LINK=ON' +
        ' -DCMAKE_C_COMPILER="' + $msvcCl + '"' +
        ' -DCMAKE_CXX_COMPILER="' + $msvcCl + '"' +
        ''
    if ($sccache) {
        $configure += ' -DMR_CCACHE=ON' +
            ' -DCMAKE_C_COMPILER_LAUNCHER="' + $sccache + '"' +
            ' -DCMAKE_CXX_COMPILER_LAUNCHER="' + $sccache + '"'
    } else {
        $configure += ' -DMR_CCACHE=OFF'
    }
    if (Test-Path (Join-Path $prefix "share\drogon\DrogonConfig.cmake")) {
        $configure += ' -DCMAKE_PREFIX_PATH="' + $prefix + '"'
    }
    $batch = 'set VSLANG=1033 && call "' + $vcvars + '" >nul && '
    if ($needsConfigure) {
        $batch += $configure + ' && '
    }
    $batch += 'cmake --build "' + $buildDir + '" --parallel ' + $parallel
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
        & $vcpkg install --triplet x64-windows "--x-install-root=$installRoot" "--overlay-ports=$(Join-Path $root 'ports')"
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

    Write-Step "Staging release package"
    $name = "matrixrouter-$Version-win-x64"
    $distRoot = Join-Path $root "dist"
    $stage = Join-Path $distRoot $name
    if (Test-Path $stage) { Remove-Item -Recurse -Force $stage }
    New-Item -ItemType Directory -Path $stage -Force | Out-Null

    Copy-Item (Join-Path $root "build\matrixrouter.exe") $stage
    Get-ChildItem (Join-Path $root "build") -Filter "*.dll" | Where-Object {
        $_.Name -notlike "gw_example_*" -and $_.Name -ne "gw_test_bad_header.dll"
    } | ForEach-Object { Copy-Item $_.FullName $stage }

    $pluginsDir = Join-Path $stage "plugins"
    New-Item -ItemType Directory -Path $pluginsDir -Force | Out-Null
    foreach ($plugin in @("gw_example_c.dll", "gw_example_cpp.dll")) {
        $src = Join-Path $root "build\$plugin"
        if (Test-Path $src) { Copy-Item $src $pluginsDir }
    }

    foreach ($dir in @("docs", "migrations", "plugin-sdk", "assets", "plugins")) {
        $src = Join-Path $root $dir
        if (Test-Path $src) {
            $dest = Join-Path $stage $dir
            New-Item -ItemType Directory -Path (Split-Path -Parent $dest) -Force | Out-Null
            Copy-Item -Recurse $src $dest
        }
    }
    Copy-Item (Join-Path $root "config.example.json") $stage
    Copy-Item (Join-Path $root "README.md") $stage
    Copy-Item (Join-Path $root "README-en.md") $stage
    Copy-Item (Join-Path $root "LICENSE") $stage
    $stagedScripts = Join-Path $stage "scripts"
    New-Item -ItemType Directory -Path $stagedScripts -Force | Out-Null
    foreach ($script in @("mock_upstream.mjs", "e2e_test.mjs")) {
        Copy-Item (Join-Path $root "scripts\$script") $stagedScripts
    }

    if (-not (Test-Path (Join-Path $stage "matrixrouter.exe"))) {
        throw "Staged gateway executable is missing"
    }
    if (-not (Test-Path (Join-Path $stage "frontend\dist\index.html"))) {
        Write-Host "Frontend is embedded in matrixrouter.exe"
    }
    if (Test-Path (Join-Path $stage "gw_test_bad_header.dll")) {
        throw "Test plugin leaked into release staging"
    }

    if (-not $SkipTests) {
        Write-Step "Running CTest"
        & ctest --test-dir (Join-Path $root "build") --output-on-failure
        if ($LASTEXITCODE -ne 0) {
            throw "CTest failed (exit code $LASTEXITCODE)."
        }

        Write-Step "Running live e2e tests"
        & node (Join-Path $root "scripts\e2e_test.mjs")
        if ($LASTEXITCODE -ne 0) {
            throw "E2E tests failed (exit code $LASTEXITCODE)."
        }
    }

    $zip = Join-Path $distRoot "$name.zip"
    if (Test-Path $zip) { Remove-Item -Force $zip }
    Compress-Archive -Path (Join-Path $stage "*") -DestinationPath $zip
    if (-not $SkipTests) {
        Write-Step "Smoke testing clean extracted release package"
        Test-StagedPackage -ZipPath $zip
    }
    Write-Host "Package ready: $zip"
    Get-ChildItem $stage | Select-Object Name, Length | Format-Table -AutoSize
}

function Test-StagedPackage {
    param([string]$ZipPath)
    $smokeRoot = Join-Path ([System.IO.Path]::GetTempPath()) ("matrixrouter-smoke-" + [Guid]::NewGuid().ToString("N"))
    $configPath = Join-Path $smokeRoot "config.json"
    $stdoutPath = Join-Path $smokeRoot "stdout.log"
    $stderrPath = Join-Path $smokeRoot "stderr.log"
    $process = $null
    $previousPassword = [Environment]::GetEnvironmentVariable("MATRIXROUTER_ADMIN_PASSWORD", "Process")
    try {
        New-Item -ItemType Directory -Path $smokeRoot -Force | Out-Null
        $packageRoot = Join-Path $smokeRoot "package"
        Expand-Archive -LiteralPath $ZipPath -DestinationPath $packageRoot -Force
        $exe = Join-Path $packageRoot "matrixrouter.exe"
        if (-not (Test-Path -LiteralPath $exe)) { throw "Extracted release is missing matrixrouter.exe" }
        if (Get-ChildItem -LiteralPath $packageRoot -Recurse -Filter "gw_test_bad_header.dll") {
            throw "Extracted release contains gw_test_bad_header.dll"
        }

        $port = [Random]::new().Next(18080, 18999)
        $config = Get-Content -LiteralPath (Join-Path $packageRoot "config.example.json") -Raw |
            ConvertFrom-Json
        $config.port = $port
        $config.database = "data\smoke.db"
        $config | ConvertTo-Json -Depth 20 | Set-Content -LiteralPath $configPath -Encoding UTF8
        [Environment]::SetEnvironmentVariable("MATRIXROUTER_ADMIN_PASSWORD", "Smoke-Strong-Password-1!", "Process")
        $process = Start-Process -FilePath $exe -ArgumentList @("--config", $configPath) `
            -WorkingDirectory $packageRoot -RedirectStandardOutput $stdoutPath `
            -RedirectStandardError $stderrPath -PassThru

        $client = [System.Net.Http.HttpClient]::new()
        try {
            $baseUrl = "http://127.0.0.1:$port"
            $ready = $false
            for ($attempt = 0; $attempt -lt 40; $attempt++) {
                Start-Sleep -Milliseconds 250
                if ($process.HasExited) { throw "Extracted release exited during smoke test" }
                try {
                    $response = $client.GetAsync("$baseUrl/dashboard").GetAwaiter().GetResult()
                    $status = [int]$response.StatusCode
                    $response.Dispose()
                    if ($status -eq 200) { $ready = $true; break }
                } catch [System.Net.Http.HttpRequestException] {
                }
            }
            if (-not $ready) { throw "Extracted release did not serve /dashboard" }

            $auth = $client.GetAsync("$baseUrl/api/auth/me").GetAwaiter().GetResult()
            if ([int]$auth.StatusCode -notin @(401, 403)) { throw "/api/auth/me returned $([int]$auth.StatusCode)" }
            $auth.Dispose()
            $protected = $client.GetAsync("$baseUrl/api/dashboard/overview").GetAwaiter().GetResult()
            if ([int]$protected.StatusCode -notin @(401, 403)) {
                throw "/api/dashboard/overview returned $([int]$protected.StatusCode) without auth"
            }
            $protected.Dispose()
        } finally {
            $client.Dispose()
        }
    } finally {
        if ($process -and -not $process.HasExited) {
            & taskkill.exe /PID $process.Id /T /F 2>$null | Out-Null
            $process.WaitForExit(5000)
        }
        [Environment]::SetEnvironmentVariable("MATRIXROUTER_ADMIN_PASSWORD", $previousPassword, "Process")
        if (Test-Path -LiteralPath $smokeRoot) {
            Remove-Item -LiteralPath $smokeRoot -Recurse -Force -ErrorAction SilentlyContinue
        }
    }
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

function Start-DevGateway {
    param(
        [string]$Executable,
        [string]$ConfigPath
    )
    $argumentList = @("--config", ('"' + $ConfigPath + '"'))
    return Start-Process -FilePath $Executable -ArgumentList $argumentList -WorkingDirectory $root -NoNewWindow -PassThru
}

function Stop-DevProcess {
    param([System.Diagnostics.Process]$Process)
    if ($Process -and -not $Process.HasExited) {
        & taskkill.exe /PID $Process.Id /T /F 2>$null | Out-Null
        $Process.WaitForExit(5000)
    }
}

function Get-DevControlState {
    param([string]$ControlPath)
    if (-not (Test-Path -LiteralPath $ControlPath -PathType Leaf)) { return "" }
    $item = Get-Item -LiteralPath $ControlPath
    return "{0}|{1}" -f $item.Length, $item.LastWriteTimeUtc.Ticks
}

function Invoke-Dev {
    $configPath = Resolve-DevConfig -ConfigPath $Config
    $devRoot = Join-Path $root ".dev"
    $devBuildDir = Join-Path $devRoot "build"
    $devControlPath = Join-Path $devRoot "rebuild-restart.request"
    New-Item -ItemType Directory -Path $devRoot -Force | Out-Null
    if (Test-Path -LiteralPath $devControlPath) { Remove-Item -LiteralPath $devControlPath -Force }

    $config = $null
    try {
        $config = Get-Content -LiteralPath $configPath -Raw | ConvertFrom-Json
    } catch {
        throw "Failed to parse config '$configPath': $($_.Exception.Message)"
    }

    if ($SkipFrontend) {
        Write-Host "Skipping Vite dev server (-SkipFrontend)."
    } else {
        $npm = Get-NpmCommand
        if (-not $npm) { throw "npm was not found on PATH. Install Node.js >= 20 or run setup." }
        $nodeModules = Join-Path $root "frontend\node_modules"
        if (-not (Test-Path -LiteralPath $nodeModules -PathType Container)) {
            Write-Step "Installing frontend dependencies for Vite"
            Install-FrontendDeps
        }
    }
    Write-Step "Building backend"
    Invoke-BackendBuild -BuildDirectory $devBuildDir -EmbedFrontend:$false

    $exe = Join-Path $devBuildDir "matrixrouter.exe"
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
    $previousControlPath = [Environment]::GetEnvironmentVariable("MATRIXROUTER_DEV_CONTROL_FILE", "Process")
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
    [Environment]::SetEnvironmentVariable("MATRIXROUTER_DEV_CONTROL_FILE", $devControlPath, "Process")
    $frontendProcess = $null
    $gatewayProcess = $null
    # PowerShell 7 runs Console.CancelKeyPress on a .NET signal thread that has
    # no runspace, so a PowerShell scriptblock delegate crashes with
    # "no runspace available". Use a C# handler registered once per session;
    # it only flips a static flag, which works on both PowerShell 7 and 5.1.
    if (-not ([System.Management.Automation.PSTypeName]'MatrixRouterDevSignal').Type) {
        Add-Type -TypeDefinition @'
using System;
public static class MatrixRouterDevSignal {
  public static volatile bool Stopping;
  private static ConsoleCancelEventHandler _handler;
  public static void Reset() { Stopping = false; }
  public static void Install() {
    if (_handler == null) {
      _handler = (s, e) => { e.Cancel = true; Stopping = true; };
      Console.CancelKeyPress += _handler;
    }
  }
  public static void Uninstall() {
    if (_handler != null) {
      Console.CancelKeyPress -= _handler;
      _handler = null;
    }
  }
}
'@
    }
    [MatrixRouterDevSignal]::Reset()
    [MatrixRouterDevSignal]::Install()
    try {
        if (-not $SkipFrontend) {
            $npm = Get-NpmCommand
            Write-Step "Starting Vite dev server"
            $frontendPath = Join-Path $root "frontend"
            $frontendProcess = Start-Process -FilePath $npm `
                -ArgumentList @("run", "dev", "--", "--host", "127.0.0.1") `
                -WorkingDirectory $frontendPath -NoNewWindow -PassThru
            Write-Host "  Vite:       http://127.0.0.1:5173/"
        }

        Write-Step "Starting gateway"
        $gatewayProcess = Start-DevGateway -Executable $exe -ConfigPath $configPath
        $controlState = Get-DevControlState -ControlPath $devControlPath
        Write-Host "  Use the admin dashboard's Rebuild & restart action to rebuild the backend."
        Write-Host "  Press Ctrl+C to stop."
        while (-not [MatrixRouterDevSignal]::Stopping) {
            Start-Sleep -Milliseconds 500
            if ($gatewayProcess -and $gatewayProcess.HasExited) {
                throw "Gateway exited with code $($gatewayProcess.ExitCode)."
            }

            $newControlState = Get-DevControlState -ControlPath $devControlPath
            if (-not $newControlState -or $newControlState -eq $controlState) { continue }
            Remove-Item -LiteralPath $devControlPath -Force -ErrorAction SilentlyContinue

            Write-Step "Manual rebuild requested, rebuilding backend"
            Stop-DevProcess -Process $gatewayProcess
            $gatewayProcess = $null
            try {
                Invoke-BackendBuild -BuildDirectory $devBuildDir -EmbedFrontend:$false
                $gatewayProcess = Start-DevGateway -Executable $exe -ConfigPath $configPath
                Write-Host "Gateway restarted."
            } catch {
                Write-Host "Backend rebuild failed: $($_.Exception.Message)" -ForegroundColor Red
                Write-Host "Fix the error, then use Rebuild & restart again." -ForegroundColor Yellow
            }
            $controlState = Get-DevControlState -ControlPath $devControlPath
        }
    } finally {
        [MatrixRouterDevSignal]::Uninstall()
        Stop-DevProcess -Process $gatewayProcess
        Stop-DevProcess -Process $frontendProcess
        [Environment]::SetEnvironmentVariable($passwordEnvName, $previousPassword, "Process")
        [Environment]::SetEnvironmentVariable("MATRIXROUTER_DEV_CONTROL_FILE", $previousControlPath, "Process")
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
        "  setup      Verify the MSVC cl.exe toolchain and install workspace dependencies (vcpkg + npm).",
        "  build      Build frontend and backend into frontend/dist and build/.",
        "  publish    Build frontend/backend, run tests, and create dist/matrixrouter-<version>-win-x64.zip.",
        "  dev        Start Vite and the backend from .dev/build; rebuild and restart manually from the admin dashboard.",
        "  help       Show this help.",
        "",
        "Options:",
        "  -Version <ver>        Release version for publish (default: 0.1.0).",
        "  -SkipTests            Skip CTest and e2e during publish.",
        "  -Config <path>        Gateway config for dev (default: config.json, then config.example.json).",
        "  -AdminPassword <pw>   First-admin bootstrap password for dev (default: env or local dev value).",
        "  -SkipFrontend         Skip the frontend dev server during dev and frontend build during build.",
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
