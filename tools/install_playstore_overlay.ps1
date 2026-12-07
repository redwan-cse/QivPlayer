# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
# User-initiated local Google Play Store overlay installer wrapper.
# Downloads Google's official Android 16 (API 36) google_apis_playstore x86_64
# package directly on the user's behalf and packs a local read-only gms_overlay.ext4.img
# without modifying system.erofs.img or committing proprietary Google binaries to Git.
[CmdletBinding()]
param(
    [string]$AndroidDir = "..\qiv-deps\stage\aosp16",
    [string]$LocalSource = "",
    [switch]$AcceptGmsDisclaimer,
    [string]$Preset = "clang-cl-relwithdebinfo"
)

$ErrorActionPreference = "Stop"
$RepoRoot = (Resolve-Path (Join-Path $PSScriptRoot "..")).Path
$Exe = Join-Path $RepoRoot "build\$Preset\host\app\qivplayer.exe"

if (-not (Test-Path $Exe)) {
    throw "qivplayer.exe not found at $Exe. Build first via .\tools\build.ps1 -Preset $Preset"
}

if (-not $AcceptGmsDisclaimer) {
    Write-Host "=============================================================================" -ForegroundColor Yellow
    Write-Host "Google Play Store & Google Play Services are proprietary Google software" -ForegroundColor Yellow
    Write-Host "NOT distributed by QivPlayer. By continuing, you agree to fetch them directly" -ForegroundColor Yellow
    Write-Host "from Google's public Android 16 SDK repository under Google's SDK License." -ForegroundColor Yellow
    Write-Host "=============================================================================" -ForegroundColor Yellow
    $ans = Read-Host "Type YES to accept and install locally"
    if ($ans -ne "YES") {
        Write-Host "Cancelled."
        exit 1
    }
}

$argsList = @(
    "--android-dir", $AndroidDir,
    "--install-gms",
    "--accept-gms-disclaimer"
)
if ($LocalSource -ne "") {
    $argsList += @("--gms-source", $LocalSource)
}

& $Exe @argsList
exit $LASTEXITCODE
