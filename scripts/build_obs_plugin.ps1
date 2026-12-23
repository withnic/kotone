param(
    [switch]$Install,
    [switch]$NoInstall,
    [switch]$CleanSdk
)

$ErrorActionPreference = "Stop"

$RepoRoot = (Resolve-Path (Join-Path $PSScriptRoot "..")).Path
$SdkRoot = Join-Path $RepoRoot "build-obs-sdk"
$BuildDir = Join-Path $RepoRoot "build-obs"
$DistDir = Join-Path $RepoRoot "dist\kotone-windows-x64"

function Find-ObsDll {
    $candidates = @()
    if ($env:OBS_DLL_PATH) { $candidates += $env:OBS_DLL_PATH }
    $candidates += "C:\Program Files\obs-studio\bin\64bit\obs.dll"
    $candidates += "C:\Program Files (x86)\obs-studio\bin\64bit\obs.dll"
    foreach ($c in $candidates) {
        if ($c -and (Test-Path -LiteralPath $c -PathType Leaf)) {
            return (Resolve-Path -LiteralPath $c).Path
        }
    }
    return $null
}

function Import-MsvcEnv {
    param([string]$VcVarsBat)
    $cmd = "call `"$VcVarsBat`" >nul && set"
    $lines = cmd.exe /c $cmd
    if ($LASTEXITCODE -ne 0) {
        throw "Failed to run vcvars64.bat: $VcVarsBat"
    }
    foreach ($line in $lines) {
        $eq = $line.IndexOf('=')
        if ($eq -gt 0) {
            $name = $line.Substring(0, $eq)
            $val = $line.Substring($eq + 1)
            [System.Environment]::SetEnvironmentVariable($name, $val, "Process")
        }
    }
}

function Detect-Toolchain {
    $vswhere = "C:\Program Files (x86)\Microsoft Visual Studio\Installer\vswhere.exe"
    if (Test-Path -LiteralPath $vswhere) {
        $vsPath = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath 2>$null
        if ($vsPath) {
            $vcvars = Join-Path $vsPath "VC\Auxiliary\Build\vcvars64.bat"
            if (Test-Path -LiteralPath $vcvars) {
                return @{ Kind = "msvc"; VsPath = $vsPath; VcVars = $vcvars }
            }
        }
    }

    $required = @("g++", "gendef", "dlltool", "ninja", "cmake")
    $missing = @()
    foreach ($tool in $required) {
        if (-not (Get-Command $tool -ErrorAction SilentlyContinue)) {
            $missing += $tool
        }
    }
    if ($missing.Count -eq 0) {
        return @{ Kind = "mingw" }
    }

    throw "No supported C++ toolchain found. Install Visual Studio 2022 (C++ Desktop workload) or MinGW-w64 (missing: $($missing -join ', '))."
}

function Invoke-Checked {
    param([string]$Label, [scriptblock]$Action)
    Write-Host "==> $Label"
    & $Action
    if ($LASTEXITCODE -ne 0) {
        throw "$Label failed with exit code $LASTEXITCODE"
    }
}

Write-Host "============================================================"
Write-Host "  Kotone OBS Plugin Builder (Windows x64)"
Write-Host "============================================================"

# 1. Locate installed OBS Studio obs.dll
$obsDll = Find-ObsDll
if (-not $obsDll) {
    throw "Could not find obs.dll. Install OBS Studio or set OBS_DLL_PATH to obs.dll."
}
$rawVer = (Get-Item -LiteralPath $obsDll).VersionInfo.ProductVersion
$obsVer = "31.0.2"
if ($rawVer -and ($rawVer -match '(\d+\.\d+\.\d+)')) {
    $obsVer = $Matches[1]
}
Write-Host "OBS DLL     : $obsDll"
Write-Host "OBS Version : $obsVer"

# 2. Detect toolchain
$tc = Detect-Toolchain
Write-Host "Toolchain   : $($tc.Kind)"
if ($tc.Kind -eq "msvc") {
    Write-Host "Loading MSVC environment from $($tc.VcVars)..."
    Import-MsvcEnv -VcVarsBat $tc.VcVars
}

# 3. Prepare cached libobs SDK
$srcDir = Join-Path $SdkRoot "src"
$incDir = Join-Path $SdkRoot "include"
$libDir = Join-Path $SdkRoot "lib"
$cmakeDir = Join-Path $SdkRoot "cmake"

if ($CleanSdk -and (Test-Path -LiteralPath $SdkRoot)) {
    Write-Host "Cleaning cached SDK directory: $SdkRoot"
    Remove-Item -LiteralPath $SdkRoot -Recurse -Force
}

New-Item -ItemType Directory -Force -Path $incDir, $libDir, $cmakeDir | Out-Null

$obsHeader = Join-Path $incDir "obs-module.h"
if (-not (Test-Path -LiteralPath $obsHeader)) {
    if (Test-Path -LiteralPath $srcDir) {
        Remove-Item -LiteralPath $srcDir -Recurse -Force
    }

    Write-Host "==> Fetching libobs public headers (branch/tag: $obsVer)"
    git clone --depth 1 --filter=blob:none --sparse --branch $obsVer https://github.com/obsproject/obs-studio.git $srcDir
    if ($LASTEXITCODE -ne 0) {
        Write-Host "Tag '$obsVer' not found or failed; falling back to 'master'..."
        if (Test-Path -LiteralPath $srcDir) {
            Remove-Item -LiteralPath $srcDir -Recurse -Force
        }
        git clone --depth 1 --filter=blob:none --sparse --branch master https://github.com/obsproject/obs-studio.git $srcDir
        if ($LASTEXITCODE -ne 0) {
            throw "Failed to clone obs-studio libobs headers."
        }
    }

    Push-Location $srcDir
    try {
        Invoke-Checked "git sparse-checkout set libobs" { git sparse-checkout set libobs }
    } finally {
        Pop-Location
    }

    Copy-Item -Recurse -Force (Join-Path $srcDir "libobs\*") $incDir

    $obsConfig = @"
#pragma once
#define OBS_VERSION "$obsVer"
#define OBS_DATA_PATH "../../data"
#define OBS_INSTALL_PREFIX ""
#define OBS_PLUGIN_DESTINATION "obs-plugins/64bit"
#define OBS_RELATIVE_PREFIX "../../"
#define OBS_RELEASE_CANDIDATE 0
#define OBS_BETA 0
"@
    $utf8NoBom = New-Object System.Text.UTF8Encoding($false)
    [System.IO.File]::WriteAllText((Join-Path $incDir "obsconfig.h"), $obsConfig, $utf8NoBom)
} else {
    Write-Host "Using cached libobs headers: $incDir"
}

$defFile = Join-Path $libDir "obs.def"
if ($tc.Kind -eq "msvc") {
    $impLib = Join-Path $libDir "obs.lib"
    $exportsTxt = Join-Path $libDir "exports.txt"
    Write-Host "==> Generating MSVC import library obs.lib from obs.dll"
    dumpbin /exports "$obsDll" | Out-File -FilePath $exportsTxt -Encoding ascii
    if ($LASTEXITCODE -ne 0) { throw "dumpbin failed." }

    $defLines = New-Object System.Collections.Generic.List[string]
    $defLines.Add("LIBRARY obs.dll")
    $defLines.Add("EXPORTS")
    foreach ($line in Get-Content -LiteralPath $exportsTxt) {
        if ($line -match '^\s+\d+\s+[0-9A-Fa-f]+\s+[0-9A-Fa-f]+\s+([A-Za-z_][A-Za-z0-9_@?$]*)') {
            $defLines.Add("  $($Matches[1])")
        }
    }
    [System.IO.File]::WriteAllLines($defFile, $defLines, [System.Text.Encoding]::ASCII)
    Invoke-Checked "lib /def:obs.def /machine:x64" { lib /def:$defFile /machine:x64 /out:$impLib }
} else {
    $impLib = Join-Path $libDir "libobs.dll.a"
    Write-Host "==> Generating MinGW import library libobs.dll.a from obs.dll"
    Push-Location $libDir
    try {
        Invoke-Checked "gendef obs.dll" { gendef "$obsDll" }
        if (-not (Test-Path -LiteralPath $defFile)) {
            throw "gendef did not produce $defFile"
        }
        Invoke-Checked "dlltool libobs.dll.a" { dlltool -d $defFile -l $impLib -D obs.dll }
    } finally {
        Pop-Location
    }
}

$incNorm = ($incDir -replace "\\", "/")
$libNorm = ($impLib -replace "\\", "/")
$cmakeCfg = @"
if(NOT TARGET OBS::libobs)
  add_library(OBS::libobs SHARED IMPORTED)
  set_target_properties(OBS::libobs PROPERTIES
    INTERFACE_INCLUDE_DIRECTORIES "$incNorm"
    INTERFACE_COMPILE_DEFINITIONS "LIBOBS_IMPORTS"
    IMPORTED_IMPLIB "$libNorm"
  )
endif()
set(libobs_FOUND TRUE)
"@
$utf8NoBom = New-Object System.Text.UTF8Encoding($false)
[System.IO.File]::WriteAllText((Join-Path $cmakeDir "libobsConfig.cmake"), $cmakeCfg, $utf8NoBom)

# 4. Configure, build, test, and install to dist/kotone-windows-x64
if ($tc.Kind -eq "msvc") {
    Invoke-Checked "cmake configure (MSVC)" {
        cmake -S $RepoRoot -B $BuildDir -G "Visual Studio 17 2022" -A x64 `
            -DKOTONE_BUILD_OBS_PLUGIN=ON `
            -DKOTONE_BUILD_TESTS=ON `
            "-Dlibobs_DIR=$cmakeDir"
    }
    Invoke-Checked "cmake build (Release)" {
        cmake --build $BuildDir --config Release
    }
    Invoke-Checked "ctest (Release)" {
        ctest --test-dir $BuildDir -C Release --output-on-failure
    }
    Invoke-Checked "cmake install -> dist" {
        cmake --install $BuildDir --config Release --prefix $DistDir
    }
} else {
    Invoke-Checked "cmake configure (MinGW Ninja)" {
        cmake -S $RepoRoot -B $BuildDir -G Ninja -DCMAKE_BUILD_TYPE=Release `
            -DKOTONE_BUILD_OBS_PLUGIN=ON `
            -DKOTONE_BUILD_TESTS=ON `
            "-Dlibobs_DIR=$cmakeDir"
    }
    Invoke-Checked "cmake build (Release)" {
        cmake --build $BuildDir
    }
    Invoke-Checked "ctest" {
        ctest --test-dir $BuildDir --output-on-failure
    }
    Invoke-Checked "cmake install -> dist" {
        cmake --install $BuildDir --prefix $DistDir
    }
}

$builtDll = Join-Path $DistDir "obs-plugins\64bit\kotone.dll"
if (-not (Test-Path -LiteralPath $builtDll)) {
    throw "Expected output DLL not found: $builtDll"
}

# 5. Verify standalone MinGW DLL dependencies
if ($tc.Kind -eq "mingw") {
    if (Get-Command objdump -ErrorAction SilentlyContinue) {
        Write-Host "==> Checking DLL dependencies with objdump"
        $deps = objdump -p "$builtDll" | Select-String -Pattern "DLL Name:"
        $deps | ForEach-Object { Write-Host "  $($_.Line.Trim())" }
        $badDeps = $deps | Where-Object { $_.Line -match 'libstdc\+\+|libgcc|libwinpthread' }
        if ($badDeps) {
            throw "kotone.dll has non-standalone MinGW runtime dependencies: $($badDeps -join ', ')"
        }
        Write-Host "  [PASS] No dynamic libstdc++/libgcc/libwinpthread dependencies."
    }
}

Write-Host ""
Write-Host "[OK] Built plugin: $builtDll"

# 6. Optional copy to OBS plugins directory (%ProgramData%\obs-studio\plugins\kotone\)
$shouldInstall = $false
if ($Install) {
    $shouldInstall = $true
} elseif ($NoInstall) {
    $shouldInstall = $false
} else {
    $obsPluginRoot = Join-Path $env:ProgramData "obs-studio\plugins\kotone"
    $answer = Read-Host "Install to '$obsPluginRoot'? [Y/n]"
    if ([string]::IsNullOrWhiteSpace($answer) -or $answer -match '^[Yy]') {
        $shouldInstall = $true
    }
}

if ($shouldInstall) {
    $obsPluginRoot = Join-Path $env:ProgramData "obs-studio\plugins\kotone"
    $dstBin = Join-Path $obsPluginRoot "bin\64bit"
    $dstLocale = Join-Path $obsPluginRoot "data\locale"
    $srcLocale = Join-Path $DistDir "data\obs-plugins\kotone\locale"

    New-Item -ItemType Directory -Force -Path $dstBin, $dstLocale | Out-Null
    Copy-Item -Force $builtDll (Join-Path $dstBin "kotone.dll")
    Copy-Item -Force (Join-Path $srcLocale "*") $dstLocale

    Write-Host ""
    Write-Host "[INSTALLED] $obsPluginRoot"
    Write-Host "  DLL    : $(Join-Path $dstBin 'kotone.dll')"
    Write-Host "  Locale : $dstLocale"
    Write-Host "Restart OBS Studio to load the updated Kotone filter."
} else {
    Write-Host "Skipped installation into OBS plugins folder."
}
