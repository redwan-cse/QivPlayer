# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
# Phase 6D automated Laptop (4 GB Job Object cap) & Desktop (1440p/4K 120 FPS) soak gate runner.
# PowerShell 5.1 compatible. Never modifies staged AOSP 16 userdata.ext4.img.

[CmdletBinding()]
param(
    [ValidateSet('laptop', 'desktop', 'both')]
    [string]$Mode = 'both',

    [ValidateRange(1, 1440)]
    [int]$Minutes = 120,

    [ValidateSet('2560x1440', '3840x2160')]
    [string]$Resolution = '2560x1440',

    [string]$OutDir = '',

    [string]$Preset = 'clang-cl-relwithdebinfo'
)

$ErrorActionPreference = 'Stop'

$repoRoot = (Resolve-Path (Join-Path $PSScriptRoot '..')).Path
$testExe = Join-Path $repoRoot ("build\" + $Preset + "\host\tests\qiv_host_tests.exe")
if (-not (Test-Path $testExe)) {
    throw "Missing test executable: $testExe. Run .\tools\build.ps1 -Preset $Preset first."
}

$stageDir = if ($env:QIV_AOSP_STAGE_DIR) {
    $env:QIV_AOSP_STAGE_DIR
} else {
    Join-Path (Split-Path $repoRoot -Parent) 'qiv-deps\stage\aosp16'
}
$stageUserdata = Join-Path $stageDir 'userdata.ext4.img'
if (-not (Test-Path $stageUserdata)) {
    throw "Missing staged AOSP 16 userdata image: $stageUserdata"
}

$udBefore = Get-Item $stageUserdata
$udBeforeTime = $udBefore.LastWriteTimeUtc
$udBeforeLen = $udBefore.Length

if ([string]::IsNullOrWhiteSpace($OutDir)) {
    $stamp = Get-Date -Format 'yyyyMMdd_HHmmss'
    $OutDir = Join-Path $repoRoot ("build\soak_reports\" + $stamp)
}
New-Item -ItemType Directory -Force -Path $OutDir | Out-Null

Write-Host "=== QivPlayer Phase 6D Soak Gate ==="
Write-Host ("Mode:       " + $Mode)
Write-Host ("Minutes:    " + $Minutes)
Write-Host ("Resolution: " + $Resolution)
Write-Host ("OutDir:     " + $OutDir)
Write-Host ("StageDir:   " + $stageDir)

$prevRun = $env:QIV_RUN_SOAK_GATE
$prevMin = $env:QIV_SOAK_MINUTES
$prevRes = $env:QIV_SOAK_RES
$prevOut = $env:QIV_SOAK_OUT_DIR

$overallExit = 0
try {
    $env:QIV_RUN_SOAK_GATE = '1'
    $env:QIV_SOAK_MINUTES = [string]$Minutes
    $env:QIV_SOAK_RES = $Resolution
    $env:QIV_SOAK_OUT_DIR = $OutDir

    if ($Mode -eq 'laptop' -or $Mode -eq 'both') {
        Write-Host "`n--- Running Laptop 4 GB Cap Soak Gate ($Minutes min) ---"
        & $testExe '[soak][laptop][hw]'
        if ($LASTEXITCODE -ne 0) {
            $overallExit = $LASTEXITCODE
            throw "Laptop soak gate failed with exit code $LASTEXITCODE"
        }
    }

    if ($Mode -eq 'desktop' -or $Mode -eq 'both') {
        Write-Host "`n--- Running Desktop $Resolution @ 120 Hz Soak Gate ($Minutes min) ---"
        & $testExe '[soak][desktop][hw]'
        if ($LASTEXITCODE -ne 0) {
            $overallExit = $LASTEXITCODE
            throw "Desktop soak gate ($Resolution) failed with exit code $LASTEXITCODE"
        }
    }
} finally {
    $env:QIV_RUN_SOAK_GATE = $prevRun
    $env:QIV_SOAK_MINUTES = $prevMin
    $env:QIV_SOAK_RES = $prevRes
    $env:QIV_SOAK_OUT_DIR = $prevOut

    $udAfter = Get-Item $stageUserdata
    if ($udAfter.LastWriteTimeUtc -ne $udBeforeTime -or $udAfter.Length -ne $udBeforeLen) {
        Write-Error "CRITICAL: Staged userdata.ext4.img was modified during soak run!"
        exit 99
    }
}

Write-Host "`n=== Soak Gate Reports ==="
Get-ChildItem $OutDir | Format-Table Name, Length, LastWriteTime
Write-Host ("Staged userdata.ext4.img verified untouched (" + $udBeforeTime.ToString('u') + ").")
exit $overallExit
