<#
.SYNOPSIS
    Build, test, and verify Sone (native Windows x64, 0 external DLLs).
.EXAMPLE
    .\scripts\build.ps1 -All
    .\scripts\build.ps1 -PalOnly
    .\scripts\build.ps1 -TestC -TestKova -CheckLayers
#>
[CmdletBinding()]
param(
    [switch]$PalOnly,
    [switch]$AppOnly,
    [switch]$TestC,
    [switch]$TestKova,
    [switch]$CheckLayers,
    [switch]$VerifyZeroDll,
    [switch]$All,
    [switch]$RebuildPal
)

$ErrorActionPreference = "Stop"
$Root = Split-Path -Parent $PSScriptRoot
Push-Location $Root

try {
    if ($RebuildPal) {
        $env:SONE_REBUILD_PALS = "1"
    }

    if (-not ($PalOnly -or $AppOnly -or $TestC -or $TestKova -or $CheckLayers -or $VerifyZeroDll -or $All)) {
        $AppOnly = $true
    }

    if ($CheckLayers -or $All) {
        Write-Host "[Sone] Checking L0-L4 architectural boundaries & invariants..." -ForegroundColor Cyan
        python scripts/check_sone_layers.py
        if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
    }

    if ($PalOnly) {
        Write-Host "[Sone] Building native C11 audio PAL..." -ForegroundColor Cyan
        python src/pal/build_native_pal.py --pal
        if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
    }

    if ($AppOnly -or $All) {
        Write-Host "[Sone] Building kova-out/bin/sone.exe (--release, /MT, 0 external DLLs)..." -ForegroundColor Cyan
        python src/pal/build_native_pal.py --build-kova-app cmd/sone/main.kova kova-out/bin/sone.exe
        if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
    }

    if ($TestC -or $All) {
        Write-Host "[Sone] Running C11 audio/DSP/sync engine tests..." -ForegroundColor Cyan
        python src/pal/build_native_pal.py --run-c-tests
        if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
    }

    if ($TestKova -or $All) {
        Write-Host "[Sone] Running Kova core, routing & B/S remote tests..." -ForegroundColor Cyan
        python src/pal/build_native_pal.py --run-kova-tests
        if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
    }

    if ($VerifyZeroDll -or $All) {
        Write-Host "[Sone] Verifying 0 external DLL dependencies via dumpbin..." -ForegroundColor Cyan
        python src/pal/build_native_pal.py --verify-zero-dll kova-out/bin/sone.exe
        if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
    }

    Write-Host "[Sone] Done." -ForegroundColor Green
}
finally {
    Pop-Location
}
