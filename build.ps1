<#
.SYNOPSIS
    Build PX-S1UD WinUSB Driver (BonDriver DLL + CLI + Tests) for both x64 and x86 using MSVC.
#>
[CmdletBinding()]
param(
    [ValidateSet("Release", "Debug")]
    [string]$Config = "Release",
    [switch]$SkipTests
)

Set-StrictMode -Version Latest
$ErrorActionPreference = "Stop"

$Root = Split-Path -Parent $MyInvocation.MyCommand.Path

function Find-VsRoot {
    $candidates = @(
        "C:\Program Files\Microsoft Visual Studio\18\Community",
        "C:\Program Files\Microsoft Visual Studio\18\Professional",
        "C:\Program Files\Microsoft Visual Studio\18\Enterprise",
        "C:\Program Files\Microsoft Visual Studio\2022\Community",
        "C:\Program Files\Microsoft Visual Studio\2022\Professional",
        "C:\Program Files\Microsoft Visual Studio\2022\Enterprise",
        "C:\Program Files (x86)\Microsoft Visual Studio\2019\Community",
        "C:\Program Files (x86)\Microsoft Visual Studio\2019\Professional",
        "C:\Program Files (x86)\Microsoft Visual Studio\2019\Enterprise"
    )
    foreach ($c in $candidates) {
        if (Test-Path (Join-Path $c "VC\Auxiliary\Build\vcvarsall.bat")) {
            return $c
        }
    }
    $vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
    if (Test-Path $vswhere) {
        $detected = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath 2>$null
        if ($detected -and (Test-Path (Join-Path $detected "VC\Auxiliary\Build\vcvarsall.bat"))) {
            return $detected
        }
    }
    throw "Visual Studio with C++ build tools not found."
}

$VsRoot = Find-VsRoot
$VcVars = Join-Path $VsRoot "VC\Auxiliary\Build\vcvarsall.bat"
$Cmake  = Join-Path $VsRoot "Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe"
$Ninja  = Join-Path $VsRoot "Common7\IDE\CommonExtensions\Microsoft\CMake\Ninja\ninja.exe"

if (-not (Test-Path $Cmake)) { $Cmake = (Get-Command cmake.exe).Source }
if (-not (Test-Path $Ninja)) { $Ninja = (Get-Command ninja.exe).Source }

Write-Host "Using Visual Studio: $VsRoot" -ForegroundColor Cyan

foreach ($arch in @("x64", "x86")) {
    Write-Host "`n=== Building $arch ($Config) ===" -ForegroundColor Cyan
    $buildDir = Join-Path $Root "build\$arch"
    $distDir  = Join-Path $Root "dist\$arch"
    New-Item -ItemType Directory -Path $buildDir -Force | Out-Null
    New-Item -ItemType Directory -Path $distDir  -Force | Out-Null

    $vcArch = if ($arch -eq "x64") { "amd64" } else { "amd64_x86" }
    $cmd = "`"$VcVars`" $vcArch && `"$Cmake`" -S `"$Root`" -B `"$buildDir`" -G Ninja -DCMAKE_MAKE_PROGRAM=`"$Ninja`" -DCMAKE_BUILD_TYPE=$Config -DCMAKE_POLICY_DEFAULT_CMP0141=NEW -DCMAKE_MSVC_DEBUG_INFORMATION_FORMAT=Embedded && `"$Cmake`" --build `"$buildDir`""
    cmd.exe /d /c $cmd
    if ($LASTEXITCODE -ne 0) {
        throw "Build failed for $arch (exit code $LASTEXITCODE)"
    }

    if (-not $SkipTests) {
        $testExe = Join-Path $buildDir "px_s1ud_tests.exe"
        Write-Host "Running unit tests ($arch)..."
        & $testExe
        if ($LASTEXITCODE -ne 0) {
            throw "Unit tests failed for $arch"
        }
    }

    Copy-Item (Join-Path $buildDir "BonDriver_PX_S1UD_WinUSB.dll") -Destination $distDir -Force
    Copy-Item (Join-Path $buildDir "px_s1ud_cli.exe") -Destination $distDir -Force
    Copy-Item (Join-Path $Root "src\bondriver\BonDriver_PX_S1UD_WinUSB.ini.sample") -Destination (Join-Path $distDir "BonDriver_PX_S1UD_WinUSB.ini") -Force
}

Write-Host "`n=== Build Complete ===" -ForegroundColor Green
Write-Host "x64 artifacts: $(Join-Path $Root 'dist\x64')"
Write-Host "x86 artifacts: $(Join-Path $Root 'dist\x86')"
